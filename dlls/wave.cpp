// wave.cpp - WAVE gamemode (server side)
//
// Flow:
//   LOBBY  (ready up with F4, vote difficulty with 7/8/9/0; starts when every
//           connected player is ready, winning vote = difficulty)
//   PREP   (countdown) <-> ACTIVE (grunts out) ... repeated per wave
//   dead players become spectators; when nobody is alive -> game over
//   STATS  (end stats on screen) -> RETRY (F4 retry / F5 leave on the client)
//   retry  = no map reload: everyone is respawned and the ready-up lobby opens again
//
// Respawn lock (cvar ss_wave_respawn_lock, default 1):
//   respawning is allowed in the lobby, during the countdown before wave 1 and while the
//   retry menu is up. It is blocked from the first wave until the retry menu shows (waves,
//   pauses between waves, game over, end stats). With the cvar at 0 players can always
//   respawn and the session never ends by game over.
//
// Start paths:
//   ss_wave_start              open the ready-up lobby
//   ss_wave_start <difficulty> skip the lobby (testing)
//   cvar ss_wave_auto 1        open the lobby automatically on every map load
//
// Formulas (wave numbers start at 1):
//   enemy count  = base(difficulty) + (wave - 1) / 2        -> +1 every 2 waves
//   tier         = (wave - 1) / 5                           -> steps up every 5 waves
//   enemy HP     = grunt HP * hpMul(difficulty)  * 1.20 ^ tier
//   enemy damage = normal   * dmgMul(difficulty) * 1.15 ^ tier   (capped at x4)
//
// Enemies are stock monster_human_grunt entities. Kills are detected by
// polling the tracked entities, so no hook in CBaseMonster::Killed is needed.
// Points come from the existing points system (points.h).

#include "extdll.h"
#include "util.h"
#include "cbase.h"
#include "monsters.h"
#include "schedule.h"
#include "weapons.h"
#include "player.h"
#include "gamerules.h"
#include "UserMessages.h"
#include "points.h"
#include "wave.h"
#include "ss_results.h"
#include "melee_kb.h"
#include "duel1v1.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WAVE_MAX_ALIVE 24		 // max grunts alive at once (extra ones queue up)
#define WAVE_START_DELAY 3.0f	 // seconds before wave 1
#define WAVE_PAUSE 5.0f			 // seconds between waves
#define WAVE_ALERT_INTERVAL 4.0f // how often idle grunts are pointed at a player
#define WAVE_NET_INTERVAL 1.0f	 // heartbeat for the client HUD
#define WAVE_STATS_HOLD 8.0f	 // seconds the end stats stay on screen
#define WAVE_STATS_TIME 9.5f	 // stats + fade, then the retry menu appears

#define WAVE_TIER_LENGTH 5
#define WAVE_HP_PER_TIER 1.20f
#define WAVE_DMG_PER_TIER 1.15f
#define WAVE_DMG_SCALE_MAX 4.0f

// grunts spawn on a ring around a living player
#define WAVE_SPAWN_MIN_DIST 300.0f // units from the player
#define WAVE_SPAWN_MAX_DIST 500.0f
#define WAVE_SPAWN_MAX_DROP 192.0f // how far down to look for a floor
#define WAVE_SPAWN_MAX_DZ 128.0f   // max height difference to the player
#define WAVE_SPAWN_ATTEMPTS 40	   // random tries before using the map spawns

#define WAVE_MAX_PLAYERS 32

// item drops from wave grunts (hand grenades, SMG grenades, rockets)
#define WAVE_MAX_DROPS 40			// pickups kept on the map at once (the oldest vanishes first)
#define WAVE_DROP_LIFETIME 45.0f	// seconds before an uncollected drop disappears
#define WAVE_DROP_BASE_CHANCE 0.40f // chance at 100 points (x1.0); scales linearly with the points of the kill
#define WAVE_DROP_MAX_CHANCE 0.85f	// the chance never goes above this
#define WAVE_DROP_W_NADE 30		// weights: which item drops once a drop happens
#define WAVE_DROP_W_SMG 25
#define WAVE_DROP_W_ROCKET 20
#define WAVE_DROP_W_SNIPER 40
#define WAVE_DROP_NADE_COUNT 2 // hand grenades inside a dropped grenade pickup

// session state. 0-4 are also what the client HUD understands.
enum
{
	WAVE_NET_OFF = 0,
	WAVE_NET_PREP,	 // countdown before a wave
	WAVE_NET_ACTIVE, // enemies out
	WAVE_NET_LOBBY,	 // ready up + difficulty vote
	WAVE_NET_RETRY,	 // retry / leave menu
	WAVE_NET_STATS	 // server only: end stats showing (sent to clients as OFF)
};

struct wave_diff_t
{
	const char* name;
	int baseCount; // grunts in wave 1
	float hpMul;
	float dmgMul;
	float spawnInterval; // seconds between two grunt spawns
};

static const wave_diff_t g_WaveDiff[WAVE_DIFF_COUNT] =
	{
		{"easy", 3, 0.75f, 0.75f, 1.5f},
		{"normal", 4, 1.00f, 1.00f, 1.0f},
		{"hard", 5, 1.25f, 1.25f, 0.7f},
		{"extreme", 6, 1.50f, 1.50f, 0.4f},
};

struct wave_state_t
{
	int state;
	int difficulty;
	int wave; // current (or upcoming, during prep) wave number
	int wavesCleared;
	int kills;
	int toSpawn; // grunts of this wave still to spawn
	int peakPoints;

	// per-player stats for the end screen + console, indexed by entity index (1..32)
	int peakBy[WAVE_MAX_PLAYERS + 1];  // best points (points reset on death, so the peak is remembered)
	int killsBy[WAVE_MAX_PLAYERS + 1]; // wave enemies killed
	int deathsBy[WAVE_MAX_PLAYERS + 1];
	bool wasAlive[WAVE_MAX_PLAYERS + 1];
	bool seen[WAVE_MAX_PLAYERS + 1]; // took part in the session
	bool inWave[WAVE_MAX_PLAYERS + 1]; // was alive during the current wave
	int wavesBy[WAVE_MAX_PLAYERS + 1]; // waves played
	char name[WAVE_MAX_PLAYERS + 1][32];

	int firstDeath;	 // slot of the first player to die (0 = nobody yet)
	int lastDeath;	 // slot of the most recent death (= last player standing at game over)
	int bestKillPts; // most points a single kill was worth
	int bestKillBy;
	float waveBeginTime;
	int fastWave, fastSecs; // quickest cleared wave (secs 0 = none yet)
	int slowWave, slowSecs;

	// sv_cheats was switched on during the session: it no longer counts for the high score
	bool cheated;

	float startTime;
	float nextWaveTime; // also used as the "retry menu appears at" time in STATS
	float nextSpawnTime;
	float nextAlertTime;
	float nextNetTime;

	float hpScale;
	float dmgScale;

	int sentState;
	int sentWave;
	int sentRemaining;
	int sentReady;
	int sentTotal;
	int sentCheats;
	int sentCheated;

	// true once the first wave has begun (mobs spawning): from then on there
	// are no respawns, dead players spectate and the gameplay cvars are forced
	bool locked;

	// lobby / retry, indexed by player entity index (1..32)
	bool readyFlag[WAVE_MAX_PLAYERS + 1];
	int voteFor[WAVE_MAX_PLAYERS + 1]; // -1 = no vote

	bool used[WAVE_MAX_ALIVE];
	EHANDLE hEnemy[WAVE_MAX_ALIVE];

	// dropped pickups, tracked so they can be cleaned up
	EHANDLE hDrop[WAVE_MAX_DROPS];
	float dropTime[WAVE_MAX_DROPS];
};

static wave_state_t g_Wave;
static int g_WaveHighScore[WAVE_DIFF_COUNT];
static bool g_WaveHighLoaded = false;

// cvars we override while a session runs (<0 = not overridden)
static float g_WavePrevAllowMonsters = -1.0f;
static float g_WavePrevAllowSpec = -1.0f;

static float g_WaveLastTime = 0.0f; // detects a new level (time restarts)
static bool g_WaveAutoArmed = true; // may auto-open the lobby on this level

static cvar_t g_cvWaveAuto = {"ss_wave_auto", "1", FCVAR_SERVER}; // default: open the lobby on every map load

// 1 = no respawn from the first wave until the retry menu shows; 0 = respawn always allowed
static cvar_t g_cvWaveRespawnLock = {"ss_wave_respawn_lock", "1", FCVAR_SERVER};

// ---------------------------------------------------------------------------
// helpers
// ---------------------------------------------------------------------------

static bool Wave_StrEqNoCase(const char* a, const char* b)
{
	while (*a && *b)
	{
		char ca = *a, cb = *b;
		if (ca >= 'A' && ca <= 'Z')
			ca += 'a' - 'A';
		if (cb >= 'A' && cb <= 'Z')
			cb += 'a' - 'A';
		if (ca != cb)
			return false;
		a++;
		b++;
	}
	return *a == 0 && *b == 0;
}

// true once a slot's player has left: the engine keeps the edict (and FL_CLIENT) after a
// disconnect, so the flags alone cannot tell
static bool g_WaveGone[WAVE_MAX_PLAYERS + 1];

// a connected human (alive, dead or spectating)
static bool Wave_IsConnected(CBaseEntity* pEnt)
{
	if (!pEnt || !pEnt->IsPlayer())
		return false;
	const int idx = ENTINDEX(pEnt->edict());
	if (idx >= 1 && idx <= WAVE_MAX_PLAYERS && g_WaveGone[idx])
		return false;
	return (pEnt->pev->flags & FL_CLIENT) != 0;
}

// a human who is still in the fight
static bool Wave_PlayerAlive(CBaseEntity* pEnt)
{
	if (!Wave_IsConnected(pEnt))
		return false;
	if ((pEnt->pev->flags & FL_SPECTATOR) != 0)
		return false;
	// SOLID_NOT also filters out observers and disconnected players
	return pEnt->IsAlive() && pEnt->pev->solid != SOLID_NOT;
}

static bool Wave_AnyPlayerAlive()
{
	for (int i = 1; i <= gpGlobals->maxClients; i++)
	{
		if (Wave_PlayerAlive(UTIL_PlayerByIndex(i)))
			return true;
	}
	return false;
}

static CBaseEntity* Wave_NearestPlayer(const Vector& origin)
{
	CBaseEntity* pBest = NULL;
	float flBest = 999999.0f;

	for (int i = 1; i <= gpGlobals->maxClients; i++)
	{
		CBaseEntity* pEnt = UTIL_PlayerByIndex(i);
		if (!Wave_PlayerAlive(pEnt))
			continue;
		float d = (pEnt->pev->origin - origin).Length();
		if (d < flBest)
		{
			flBest = d;
			pBest = pEnt;
		}
	}
	return pBest;
}

// copies a player name without '%' / newlines (the text goes through client print functions)
static void Wave_CopyName(char* out, int size, const char* name)
{
	int n = 0;
	for (; name && name[n] && n < size - 1; n++)
	{
		const char c = name[n];
		out[n] = (c == '%' || c == '\n' || c == '\r') ? ' ' : c;
	}
	out[n] = 0;
}

// Every frame while waves run: points reset to 0 when the player dies, so remember the best
// value seen; also tracks names and deaths for the end stats.
static void Wave_SamplePoints()
{
	for (int i = 1; i <= gpGlobals->maxClients; i++)
	{
		CBaseEntity* pEnt = UTIL_PlayerByIndex(i);
		if (!pEnt || !pEnt->IsPlayer())
			continue;
		CBasePlayer* pPlayer = (CBasePlayer*)pEnt;
		if (pPlayer->m_iPoints > g_Wave.peakPoints)
			g_Wave.peakPoints = pPlayer->m_iPoints;

		if (i > WAVE_MAX_PLAYERS)
			continue;
		if (!Wave_IsConnected(pEnt))
		{
			g_Wave.wasAlive[i] = false;
			continue;
		}

		Wave_CopyName(g_Wave.name[i], sizeof(g_Wave.name[i]), STRING(pPlayer->pev->netname));

		if (pPlayer->m_iPoints > g_Wave.peakBy[i])
			g_Wave.peakBy[i] = pPlayer->m_iPoints;

		// a death = alive last frame, dead (not spectating) now
		const bool alive = Wave_PlayerAlive(pEnt);
		// "played" = was alive during at least one wave
		if (alive && g_Wave.state == WAVE_NET_ACTIVE)
			g_Wave.seen[i] = g_Wave.inWave[i] = true;
		if (g_Wave.wasAlive[i] && !alive && pEnt->pev->deadflag != DEAD_NO &&
			(pEnt->pev->flags & FL_SPECTATOR) == 0)
		{
			g_Wave.deathsBy[i]++;
			if (g_Wave.firstDeath == 0)
				g_Wave.firstDeath = i;
			g_Wave.lastDeath = i;
		}
		g_Wave.wasAlive[i] = alive;
	}
}

static void Wave_ResetPeaks()
{
	g_Wave.peakPoints = 0;
	for (int i = 0; i <= WAVE_MAX_PLAYERS; i++)
	{
		g_Wave.peakBy[i] = 0;
		g_Wave.killsBy[i] = 0;
		g_Wave.deathsBy[i] = 0;
		g_Wave.wasAlive[i] = false;
		g_Wave.seen[i] = false;
		g_Wave.inWave[i] = false;
		g_Wave.wavesBy[i] = 0;
		g_Wave.name[i][0] = 0;
	}
	g_Wave.firstDeath = 0;
	g_Wave.lastDeath = 0;
	g_Wave.bestKillPts = 0;
	g_Wave.bestKillBy = 0;
	g_Wave.waveBeginTime = 0.0f;
	g_Wave.fastWave = g_Wave.fastSecs = 0;
	g_Wave.slowWave = g_Wave.slowSecs = 0;
	g_Wave.cheated = false;
}

static int Wave_EnemyCount(int wave)
{
	return g_WaveDiff[g_Wave.difficulty].baseCount + (wave - 1) / 2;
}

static int Wave_AliveCount()
{
	int n = 0;
	for (int i = 0; i < WAVE_MAX_ALIVE; i++)
	{
		if (g_Wave.used[i])
			n++;
	}
	return n;
}

static bool Wave_IsEnemyDead(CBaseEntity* pEnt)
{
	if (!pEnt)
		return true;
	if (pEnt->pev->deadflag != DEAD_NO)
		return true;
	CBaseMonster* pMon = pEnt->MyMonsterPointer();
	if (pMon && pMon->HasMemory(bits_MEMORY_KILLED))
		return true;
	return false;
}

static int Wave_SlotOf(CBasePlayer* pPlayer)
{
	if (!pPlayer)
		return 0;
	int idx = ENTINDEX(pPlayer->edict());
	if (idx < 1 || idx > WAVE_MAX_PLAYERS)
		return 0;
	return idx;
}

// ---------------------------------------------------------------------------
// cvars forced on while a session runs
// ---------------------------------------------------------------------------

static void Wave_ApplyCvars()
{
	// multiplayer gamerules delete monsters unless mp_allowmonsters is 1
	if (g_WavePrevAllowMonsters < 0.0f)
		g_WavePrevAllowMonsters = CVAR_GET_FLOAT("mp_allowmonsters");
	CVAR_SET_FLOAT("mp_allowmonsters", 1);

	// dead players become spectators
	if (g_WavePrevAllowSpec < 0.0f)
		g_WavePrevAllowSpec = CVAR_GET_FLOAT("allow_spectators");
	CVAR_SET_FLOAT("allow_spectators", 1);
}

static void Wave_RestoreCvars()
{
	if (g_WavePrevAllowMonsters >= 0.0f)
	{
		CVAR_SET_FLOAT("mp_allowmonsters", g_WavePrevAllowMonsters);
		g_WavePrevAllowMonsters = -1.0f;
	}
	if (g_WavePrevAllowSpec >= 0.0f)
	{
		CVAR_SET_FLOAT("allow_spectators", g_WavePrevAllowSpec);
		g_WavePrevAllowSpec = -1.0f;
	}
}

// ---------------------------------------------------------------------------
// high score (one value per difficulty, <gamedir>/wave_highscore.txt)
// ---------------------------------------------------------------------------

static void Wave_HighScorePath(char* out)
{
	char dir[256];
	dir[0] = 0;
	GET_GAME_DIR(dir);
	sprintf(out, "%s/wave_highscore.txt", dir);
}

static void Wave_LoadHighScores()
{
	if (g_WaveHighLoaded)
		return;
	g_WaveHighLoaded = true;

	for (int i = 0; i < WAVE_DIFF_COUNT; i++)
		g_WaveHighScore[i] = 0;

	char path[300];
	Wave_HighScorePath(path);
	FILE* f = fopen(path, "r");
	if (!f)
		return;
	for (int i = 0; i < WAVE_DIFF_COUNT; i++)
	{
		int v = 0;
		if (fscanf(f, "%d", &v) == 1)
			g_WaveHighScore[i] = v;
	}
	fclose(f);
}

static void Wave_SaveHighScores()
{
	char path[300];
	Wave_HighScorePath(path);
	FILE* f = fopen(path, "w");
	if (!f)
		return;
	for (int i = 0; i < WAVE_DIFF_COUNT; i++)
		fprintf(f, "%d\n", g_WaveHighScore[i]);
	fclose(f);
}

// ---------------------------------------------------------------------------
// lobby / retry bookkeeping
// ---------------------------------------------------------------------------

static void Wave_ResetFlags()
{
	for (int i = 0; i <= WAVE_MAX_PLAYERS; i++)
	{
		g_Wave.readyFlag[i] = false;
		g_Wave.voteFor[i] = -1;
	}
}

// counts connected players, how many are ready, and the difficulty votes
static void Wave_CountReady(int& total, int& ready, int* votes)
{
	total = 0;
	ready = 0;
	if (votes)
	{
		for (int k = 0; k < WAVE_DIFF_COUNT; k++)
			votes[k] = 0;
	}

	for (int i = 1; i <= gpGlobals->maxClients && i <= WAVE_MAX_PLAYERS; i++)
	{
		if (!Wave_IsConnected(UTIL_PlayerByIndex(i)))
			continue;
		total++;
		if (g_Wave.readyFlag[i])
			ready++;
		if (votes && g_Wave.voteFor[i] >= 0 && g_Wave.voteFor[i] < WAVE_DIFF_COUNT)
			votes[g_Wave.voteFor[i]]++;
	}
}

// most votes wins, ties go to the easier difficulty, no votes = normal
static int Wave_TallyVotes()
{
	int total, ready, votes[WAVE_DIFF_COUNT];
	Wave_CountReady(total, ready, votes);

	int best = WAVE_DIFF_NORMAL;
	int bestVotes = 0;
	for (int i = 0; i < WAVE_DIFF_COUNT; i++)
	{
		if (votes[i] > bestVotes)
		{
			bestVotes = votes[i];
			best = i;
		}
	}
	return best;
}

// ---------------------------------------------------------------------------
// networking: one message per connected player (carries that player's flags)
// ---------------------------------------------------------------------------

static void Wave_Send(bool force)
{
	if (gmsgWaveState == 0)
		return;

	int remaining = 0;
	if (g_Wave.state == WAVE_NET_PREP || g_Wave.state == WAVE_NET_ACTIVE)
		remaining = g_Wave.toSpawn + Wave_AliveCount();

	const int netState = g_Wave.state; // the client HUD draws the end stats in state 5
	const int cheated = g_Wave.cheated ? 1 : 0;

	// lobby only: tell the HUD when sv_cheats blocks the start
	const int cheats = (g_Wave.state == WAVE_NET_LOBBY && CVAR_GET_FLOAT("sv_cheats") > 0) ? 1 : 0;

	int total = 0, ready = 0, votes[WAVE_DIFF_COUNT];
	Wave_CountReady(total, ready, votes);

	if (!force && g_Wave.state == g_Wave.sentState && g_Wave.wave == g_Wave.sentWave &&
		remaining == g_Wave.sentRemaining && ready == g_Wave.sentReady &&
		total == g_Wave.sentTotal && cheats == g_Wave.sentCheats && cheated == g_Wave.sentCheated &&
		gpGlobals->time < g_Wave.nextNetTime)
		return;

	g_Wave.sentState = g_Wave.state;
	g_Wave.sentWave = g_Wave.wave;
	g_Wave.sentRemaining = remaining;
	g_Wave.sentReady = ready;
	g_Wave.sentTotal = total;
	g_Wave.sentCheats = cheats;
	g_Wave.sentCheated = cheated;
	g_Wave.nextNetTime = gpGlobals->time + WAVE_NET_INTERVAL;

	for (int i = 1; i <= gpGlobals->maxClients && i <= WAVE_MAX_PLAYERS; i++)
	{
		CBaseEntity* pEnt = UTIL_PlayerByIndex(i);
		if (!Wave_IsConnected(pEnt))
			continue;

		MESSAGE_BEGIN(MSG_ONE, gmsgWaveState, NULL, pEnt->pev);
		WRITE_BYTE(netState);
		WRITE_SHORT(g_Wave.wave);
		WRITE_SHORT(remaining);
		WRITE_BYTE(g_Wave.difficulty);
		WRITE_BYTE(ready);
		WRITE_BYTE(total);
		WRITE_BYTE(votes[0]);
		WRITE_BYTE(votes[1]);
		WRITE_BYTE(votes[2]);
		WRITE_BYTE(votes[3]);
		WRITE_BYTE(g_Wave.readyFlag[i] ? 1 : 0);
		WRITE_BYTE(g_Wave.voteFor[i] < 0 ? 255 : g_Wave.voteFor[i]);
		WRITE_BYTE(cheats);
		WRITE_BYTE(cheated); // run no longer counts for the high score
		MESSAGE_END();
	}
}

// true while the pickup is still lying on the map (a picked-up weapon becomes part of
// the player's inventory and must NOT be removed by us)
static bool Wave_DropIsLoose(CBaseEntity* pEnt)
{
	return pEnt && pEnt->pev->owner == NULL && pEnt->pev->movetype != MOVETYPE_FOLLOW;
}

static void Wave_ClearDrops(bool removeThem)
{
	for (int i = 0; i < WAVE_MAX_DROPS; i++)
	{
		if (removeThem)
		{
			CBaseEntity* pEnt = g_Wave.hDrop[i];
			if (pEnt && Wave_DropIsLoose(pEnt))
				UTIL_Remove(pEnt);
		}
		g_Wave.hDrop[i] = NULL;
		g_Wave.dropTime[i] = 0.0f;
	}
}

// removes drops that have been lying around too long (picked-up ones are just forgotten)
static void Wave_UpdateDrops()
{
	const float now = gpGlobals->time;
	for (int i = 0; i < WAVE_MAX_DROPS; i++)
	{
		CBaseEntity* pEnt = g_Wave.hDrop[i];
		if (!pEnt)
			continue;
		if (now - g_Wave.dropTime[i] > WAVE_DROP_LIFETIME)
		{
			if (Wave_DropIsLoose(pEnt))
				UTIL_Remove(pEnt);
			g_Wave.hDrop[i] = NULL;
		}
	}
}

// creates one weighted-random pickup at the given position
static void Wave_SpawnDrop(const Vector& origin)
{
	const int totalWeight = WAVE_DROP_W_NADE + WAVE_DROP_W_SMG + WAVE_DROP_W_ROCKET + WAVE_DROP_W_SNIPER;
	const int roll = RANDOM_LONG(0, totalWeight - 1);

	const char* classname = "ammo_rpgclip"; // rockets
	bool isGrenade = false;
	if (roll < WAVE_DROP_W_NADE)
	{
		classname = "weapon_handgrenade";
		isGrenade = true;
	}
	else if (roll < WAVE_DROP_W_NADE + WAVE_DROP_W_SMG)
	{
		classname = "ammo_ARgrenades"; // MP5 / SMG grenades
	}
	else if (roll >= WAVE_DROP_W_NADE + WAVE_DROP_W_SMG + WAVE_DROP_W_ROCKET)
	{
		classname = "ammo_sniper"; // sniper ammo
	}

	CBaseEntity* pItem = CBaseEntity::Create(classname, origin, Vector(0, RANDOM_FLOAT(0.0f, 360.0f), 0), NULL);
	if (!pItem)
		return;

	// multiplayer rules respawn ammo/weapons at the same spot after pickup unless
	// this flag is set (it is read at pickup time, so setting it now is fine)
	pItem->pev->spawnflags |= SF_NORESPAWN;

	// a dropped hand-grenade weapon gives its default ammo (5): lower it
	if (isGrenade)
		static_cast<CBasePlayerWeapon*>(pItem)->m_iDefaultAmmo = WAVE_DROP_NADE_COUNT;

	// small toss so drops from a squad do not stack on one spot
	pItem->pev->velocity = Vector(RANDOM_FLOAT(-70.0f, 70.0f), RANDOM_FLOAT(-70.0f, 70.0f), RANDOM_FLOAT(110.0f, 180.0f));

	// remember it: reuse an empty slot, otherwise replace the oldest drop
	int slot = -1;
	float oldest = 1.0e30f;
	for (int i = 0; i < WAVE_MAX_DROPS; i++)
	{
		CBaseEntity* pOld = g_Wave.hDrop[i];
		if (!pOld)
		{
			slot = i;
			break;
		}
		if (g_Wave.dropTime[i] < oldest)
		{
			oldest = g_Wave.dropTime[i];
			slot = i;
		}
	}

	CBaseEntity* pReplaced = g_Wave.hDrop[slot];
	if (pReplaced && Wave_DropIsLoose(pReplaced))
		UTIL_Remove(pReplaced);

	g_Wave.hDrop[slot] = pItem;
	g_Wave.dropTime[slot] = gpGlobals->time;
}

static void Wave_ClearEnemies(bool removeAlive)
{
	Wave_ClearDrops(removeAlive);

	for (int i = 0; i < WAVE_MAX_ALIVE; i++)
	{
		if (g_Wave.used[i] && removeAlive)
		{
			CBaseEntity* pEnt = g_Wave.hEnemy[i];
			if (pEnt)
				UTIL_Remove(pEnt);
		}
		g_Wave.used[i] = false;
		g_Wave.hEnemy[i] = NULL;
	}
}

// frees slots of dead/removed grunts, counts kills, returns grunts still alive
static int Wave_ReapEnemies()
{
	int alive = 0;
	for (int i = 0; i < WAVE_MAX_ALIVE; i++)
	{
		if (!g_Wave.used[i])
			continue;

		CBaseEntity* pEnt = g_Wave.hEnemy[i];
		if (Wave_IsEnemyDead(pEnt))
		{
			g_Wave.kills++;
			g_Wave.used[i] = false;
			g_Wave.hEnemy[i] = NULL;
		}
		else
		{
			alive++;
		}
	}
	return alive;
}

static int Wave_CollectSpawns(CBaseEntity** out, int max)
{
	static const char* names[] = {"info_wave_spawn", "info_player_deathmatch", "info_player_start"};

	for (int n = 0; n < 3; n++)
	{
		int count = 0;
		CBaseEntity* pSpot = NULL;
		while (count < max && (pSpot = UTIL_FindEntityByClassname(pSpot, names[n])) != NULL)
			out[count++] = pSpot;
		if (count > 0)
			return count;
	}
	return 0;
}

// fallback: map spawn points (info_wave_spawn / deathmatch / player start)
static bool Wave_SpawnEnemyAtMapSpot(int slot)
{
	CBaseEntity* spawns[64];
	int n = Wave_CollectSpawns(spawns, 64);
	if (n == 0)
		return false;

	int start = RANDOM_LONG(0, n - 1);
	for (int k = 0; k < n; k++)
	{
		CBaseEntity* pSpot = spawns[(start + k) % n];
		Vector origin = pSpot->pev->origin + Vector(0, 0, 1);

		// skip spots that are blocked (player, another grunt, geometry)
		TraceResult tr;
		UTIL_TraceHull(origin, origin, dont_ignore_monsters, human_hull, NULL, &tr);
		if (tr.fStartSolid != 0 || tr.fAllSolid != 0)
			continue;

		CBaseEntity* pEnt = CBaseEntity::Create("monster_human_grunt", origin, pSpot->pev->angles, NULL);
		if (!pEnt)
			return false;

		// HP scaling (Spawn() already set pev->health from the skill cvar)
		float hp = pEnt->pev->health * g_Wave.hpScale;
		if (hp < 1.0f)
			hp = 1.0f;
		pEnt->pev->health = hp;
		pEnt->pev->max_health = hp;

		g_Wave.hEnemy[slot] = pEnt;
		g_Wave.used[slot] = true;
		return true;
	}
	return false;
}

// Finds a safe floor position 300-500 units from a random living player.
// Rejects: walls between player and spot, no floor (void), different floor
// level, water/slime/lava, and spots where a grunt would be stuck or overlap
// another monster/player.
static bool Wave_FindSpotNearPlayer(Vector& outOrigin, Vector& outAngles)
{
	CBaseEntity* players[WAVE_MAX_PLAYERS];
	int np = 0;
	for (int i = 1; i <= gpGlobals->maxClients && np < WAVE_MAX_PLAYERS; i++)
	{
		CBaseEntity* pEnt = UTIL_PlayerByIndex(i);
		if (Wave_PlayerAlive(pEnt))
			players[np++] = pEnt;
	}
	if (np == 0)
		return false;

	for (int attempt = 0; attempt < WAVE_SPAWN_ATTEMPTS; attempt++)
	{
		CBaseEntity* pPlayer = players[RANDOM_LONG(0, np - 1)];
		const Vector center = pPlayer->pev->origin;

		const float yaw = RANDOM_FLOAT(0.0f, 360.0f) * (3.14159265f / 180.0f);
		const float dist = RANDOM_FLOAT(WAVE_SPAWN_MIN_DIST, WAVE_SPAWN_MAX_DIST);
		const Vector cand = center + Vector(cosf(yaw) * dist, sinf(yaw) * dist, 0);

		TraceResult tr;

		// 1) straight path from the player must be clear: no walls in between
		UTIL_TraceHull(center, cand, ignore_monsters, human_hull, ENT(pPlayer->pev), &tr);
		if (tr.fStartSolid != 0 || tr.flFraction < 1.0f)
			continue;

		// 2) drop to the floor; no floor means void / under the map
		const Vector top = cand + Vector(0, 0, 48);
		const Vector bottom = cand - Vector(0, 0, WAVE_SPAWN_MAX_DROP);
		UTIL_TraceHull(top, bottom, ignore_monsters, human_hull, NULL, &tr);
		if (tr.fStartSolid != 0 || tr.fAllSolid != 0 || tr.flFraction >= 1.0f)
			continue;

		const Vector spot = tr.vecEndPos + Vector(0, 0, 1);

		// 3) roughly the player's level (no spawning on a far-away ledge)
		if (fabsf(spot.z - center.z) > WAVE_SPAWN_MAX_DZ)
			continue;

		// 4) open air only: no water, slime, lava or solid at feet/head
		if (UTIL_PointContents(spot) != CONTENTS_EMPTY)
			continue;
		if (UTIL_PointContents(spot + Vector(0, 0, 36)) != CONTENTS_EMPTY)
			continue;

		// 5) final fit check, also rejects overlap with monsters/players
		UTIL_TraceHull(spot, spot, dont_ignore_monsters, human_hull, NULL, &tr);
		if (tr.fStartSolid != 0 || tr.fAllSolid != 0)
			continue;

		outOrigin = spot;
		outAngles = UTIL_VecToAngles(center - spot);
		outAngles.x = 0;
		outAngles.z = 0;
		return true;
	}
	return false;
}

static bool Wave_CreateGrunt(const Vector& origin, const Vector& angles, int slot)
{
	CBaseEntity* pEnt = CBaseEntity::Create("monster_human_grunt", origin, angles, NULL);
	if (!pEnt)
		return false;

	float hp = pEnt->pev->health * g_Wave.hpScale;
	if (hp < 1.0f)
		hp = 1.0f;
	pEnt->pev->health = hp;
	pEnt->pev->max_health = hp;

	g_Wave.hEnemy[slot] = pEnt;
	g_Wave.used[slot] = true;
	return true;
}

static bool Wave_SpawnEnemy(int slot)
{
	Vector origin, angles;
	if (Wave_FindSpotNearPlayer(origin, angles))
		return Wave_CreateGrunt(origin, angles, slot);

	// no safe spot near the player this try: use the map spawn points
	return Wave_SpawnEnemyAtMapSpot(slot);
}

// point idle grunts at the nearest player so a wave cannot stall
static void Wave_AlertEnemies()
{
	for (int i = 0; i < WAVE_MAX_ALIVE; i++)
	{
		if (!g_Wave.used[i])
			continue;

		CBaseEntity* pEnt = g_Wave.hEnemy[i];
		if (!pEnt)
			continue;
		CBaseMonster* pMon = pEnt->MyMonsterPointer();
		if (!pMon)
			continue;

		CBaseEntity* pCurrent = pMon->m_hEnemy;
		if (pCurrent && pCurrent->IsAlive())
			continue;

		CBaseEntity* pTarget = Wave_NearestPlayer(pMon->pev->origin);
		if (!pTarget)
			continue;

		// 1v1 duelists are ghosts: never target them
		if (pTarget->pev->flags & FL_NOTARGET)
			continue;
		if (Duel1v1_Separated(pEnt->edict(), pTarget->edict()))
			continue;

		pMon->m_hEnemy = pTarget;
		pMon->m_vecEnemyLKP = pTarget->pev->origin;
		pMon->SetConditions(bits_COND_NEW_ENEMY);
	}
}

// Called by the points system after a player's kill is scored. Only wave
// grunts drop things. The chance grows with the points that kill was worth:
//   chance = WAVE_DROP_BASE_CHANCE x (points / 100), capped at WAVE_DROP_MAX_CHANCE
//   100 pts -> 10%   150 pts -> 15%   242 pts -> 24%   400 pts -> 40%   850+ pts -> 85%
void Wave_OnPlayerKill(CBaseEntity* pVictim, int pointsGained, CBasePlayer* pKiller)
{
	if (!pVictim || g_Wave.state != WAVE_NET_ACTIVE)
		return;

	// is the victim one of our tracked grunts? (it is flagged dead only next frame, so the slot is still used)
	bool isWaveGrunt = false;
	for (int i = 0; i < WAVE_MAX_ALIVE; i++)
	{
		if (!g_Wave.used[i])
			continue;
		CBaseEntity* pEnt = g_Wave.hEnemy[i];
		if (pEnt && pEnt->pev == pVictim->pev)
		{
			isWaveGrunt = true;
			break;
		}
	}
	if (!isWaveGrunt)
		return;

	// stats: kills per player and the best single kill
	const int killer = Wave_SlotOf(pKiller);
	if (killer > 0)
	{
		g_Wave.killsBy[killer]++;
		if (pointsGained > g_Wave.bestKillPts)
		{
			g_Wave.bestKillPts = pointsGained;
			g_Wave.bestKillBy = killer;
		}
	}

	float chance = WAVE_DROP_BASE_CHANCE * ((float)pointsGained / 100.0f);
	if (chance > WAVE_DROP_MAX_CHANCE)
		chance = WAVE_DROP_MAX_CHANCE;

	if (RANDOM_FLOAT(0.0f, 1.0f) < chance)
		Wave_SpawnDrop(pVictim->pev->origin + Vector(0, 0, 24));
}

float Wave_DamageScale(entvars_t* pevAttacker)
{
	if (g_Wave.state == WAVE_NET_OFF || !pevAttacker)
		return 1.0f;

	for (int i = 0; i < WAVE_MAX_ALIVE; i++)
	{
		if (!g_Wave.used[i])
			continue;
		CBaseEntity* pEnt = g_Wave.hEnemy[i];
		if (pEnt && pEnt->pev == pevAttacker)
			return g_Wave.dmgScale;
	}
	return 1.0f;
}

// ---------------------------------------------------------------------------
// session flow
// ---------------------------------------------------------------------------

static void Wave_BeginWave()
{
	const wave_diff_t& d = g_WaveDiff[g_Wave.difficulty];
	int tier = (g_Wave.wave - 1) / WAVE_TIER_LENGTH;

	g_Wave.hpScale = d.hpMul * powf(WAVE_HP_PER_TIER, (float)tier);
	g_Wave.dmgScale = d.dmgMul * powf(WAVE_DMG_PER_TIER, (float)tier);
	if (g_Wave.dmgScale > WAVE_DMG_SCALE_MAX)
		g_Wave.dmgScale = WAVE_DMG_SCALE_MAX;

	g_Wave.toSpawn = Wave_EnemyCount(g_Wave.wave);
	g_Wave.nextSpawnTime = gpGlobals->time;
	g_Wave.nextAlertTime = gpGlobals->time + WAVE_ALERT_INTERVAL;
	g_Wave.state = WAVE_NET_ACTIVE;
	g_Wave.waveBeginTime = gpGlobals->time;

	// mobs are about to spawn: from now on no respawns, dead players spectate,
	// and mp_allowmonsters / allow_spectators are forced (restored on stop)
	g_Wave.locked = true;
	Wave_ApplyCvars();

	char msg[64];
	sprintf(msg, "WAVE %d", g_Wave.wave);
	UTIL_ClientPrintAll(HUD_PRINTCENTER, msg);
}

// a wave ended (cleared or lost): count it for everybody who played it
static void Wave_CountPlayed()
{
	for (int i = 1; i <= WAVE_MAX_PLAYERS; i++)
	{
		if (g_Wave.inWave[i])
			g_Wave.wavesBy[i]++;
		g_Wave.inWave[i] = false;
	}
}

static void Wave_Cleared()
{
	Wave_CountPlayed();

	// fastest / slowest wave of the session
	int dur = (int)(gpGlobals->time - g_Wave.waveBeginTime + 0.5f);
	if (dur < 1)
		dur = 1;
	if (g_Wave.fastSecs == 0 || dur < g_Wave.fastSecs)
	{
		g_Wave.fastSecs = dur;
		g_Wave.fastWave = g_Wave.wave;
	}
	if (dur > g_Wave.slowSecs)
	{
		g_Wave.slowSecs = dur;
		g_Wave.slowWave = g_Wave.wave;
	}

	g_Wave.wavesCleared++;
	g_Wave.wave++;
	g_Wave.state = WAVE_NET_PREP;
	g_Wave.nextWaveTime = gpGlobals->time + WAVE_PAUSE;

	UTIL_ClientPrintAll(HUD_PRINTCENTER, "WAVE CLEARED");
}

// ends the session completely (state OFF, cvars restored, HUD hidden)
static void Wave_Stop(bool removeEnemies)
{
	Wave_RestoreCvars();
	Wave_ClearEnemies(removeEnemies);
	g_Wave.state = WAVE_NET_OFF;
	g_Wave.toSpawn = 0;
	g_Wave.locked = false;
	Wave_Send(true);
}

// dead players become spectators instead of respawning (multiplayer only;
// in singleplayer death still reloads the map)
static void Wave_SpectateDead()
{
	if (!g_pGameRules || !g_pGameRules->IsMultiplayer())
		return;

	for (int i = 1; i <= gpGlobals->maxClients; i++)
	{
		CBaseEntity* pEnt = UTIL_PlayerByIndex(i);
		if (!Wave_IsConnected(pEnt))
			continue;

		// wait until the death animation is over
		const int d = pEnt->pev->deadflag;
		if (d != DEAD_DEAD && d != DEAD_RESPAWNABLE)
			continue;

		CBasePlayer* pPlayer = (CBasePlayer*)pEnt;
		if ((pPlayer->m_afPhysicsFlags & PFLAG_OBSERVER) != 0)
			continue;

		pPlayer->StartObserver(pPlayer->pev->origin, pPlayer->pev->angles);
	}
}

static bool Wave_LockOn()
{
	return CVAR_GET_FLOAT("ss_wave_respawn_lock") > 0;
}

// brings one dead / spectating player back with a normal spawn. Works in solo too
// (Spawn() directly, never the "reload" of the stock single-player respawn).
static void Wave_RespawnPlayer(CBasePlayer* pPlayer)
{
	if (!pPlayer || !Wave_IsConnected(pPlayer))
		return;

	const bool observer = pPlayer->pev->iuser1 != 0 || (pPlayer->m_afPhysicsFlags & PFLAG_OBSERVER) != 0;
	if (pPlayer->IsAlive() && !observer)
		return;

	// leave observer mode (StartObserver / death cam left these set)
	pPlayer->pev->iuser1 = 0;
	pPlayer->pev->iuser2 = 0;
	pPlayer->m_hObserverTarget = NULL;
	pPlayer->m_iHideHUD = 0;
	pPlayer->pev->team = 0;

	pPlayer->Spawn();
	pPlayer->pev->effects |= EF_NOINTERP;
}

static void Wave_RespawnAllDead()
{
	for (int i = 1; i <= gpGlobals->maxClients; i++)
	{
		CBaseEntity* pEnt = UTIL_PlayerByIndex(i);
		if (Wave_IsConnected(pEnt))
			Wave_RespawnPlayer((CBasePlayer*)pEnt);
	}
}

// one line of the end stats on every client console (+ the server console when dedicated)
static void Wave_PrintLine(const char* line)
{
	UTIL_ClientPrintAll(HUD_PRINTCONSOLE, line);
	if (IS_DEDICATED_SERVER())
		ALERT(at_console, "%s", line);
}

// sv_cheats was switched on while a session runs: tell everybody, the run stops counting
// for the high score (it can still be played)
static void Wave_FlagCheats()
{
	g_Wave.cheated = true;
	UTIL_ClientPrintAll(HUD_PRINTCENTER, "CHEATS ENABLED\nThis run no longer counts for the high score");
	Wave_PrintLine("[wave] sv_cheats was enabled during the run: it no longer counts for the high score.\n");
	Wave_Send(true);
}

#define WAVE_STATS_ROWS 8 // players shown on the end stats screen

// ranked servers only: the run, with the verified players still connected
static void Wave_SaveResult(int secs)
{
	if (g_Wave.cheated || !SSResults_Enabled())
		return;

	static char body[8192];
	body[0] = 0;
	SSResults_Add(body, sizeof(body), "\"difficulty\":\"%s\",\"wave_reached\":%d,\"waves_cleared\":%d,\"duration\":%d,\"players\":[",
		g_WaveDiff[g_Wave.difficulty].name, g_Wave.wave, g_Wave.wavesCleared, secs);

	int count = 0;
	for (int i = 1; i <= gpGlobals->maxClients && i <= WAVE_MAX_PLAYERS; i++)
	{
		CBaseEntity* pEnt = UTIL_PlayerByIndex(i);
		char id[SS_PLAYERID_LEN];
		if (!g_Wave.seen[i] || g_Wave.wavesBy[i] < 1 || !Wave_IsConnected(pEnt) ||
			!SSResults_PlayerID((CBasePlayer*)pEnt, id, sizeof(id)))
			continue;

		SSResults_Add(body, sizeof(body), "%s{\"player_id\":\"%s\",\"name\":", count++ ? "," : "", id);
		SSResults_String(body, sizeof(body), g_Wave.name[i]);
		SSResults_Add(body, sizeof(body), ",\"points\":%d,\"kills\":%d,\"deaths\":%d,\"waves_played\":%d}",
			g_Wave.peakBy[i], g_Wave.killsBy[i], g_Wave.deathsBy[i], g_Wave.wavesBy[i]);
	}
	SSResults_Add(body, sizeof(body), "]");

	if (count > 0)
		SSResults_Write("wave", body);
}

static void Wave_GameOver()
{
	Wave_LoadHighScores();
	Wave_SamplePoints();
	Wave_CountPlayed();

	const int diff = g_Wave.difficulty;
	const int secs = (int)(gpGlobals->time - g_Wave.startTime);

	Wave_SaveResult(secs);

	// only players still connected count: those who left are not in seen[]
	g_Wave.peakPoints = 0;
	for (int i = 1; i <= WAVE_MAX_PLAYERS; i++)
	{
		if (g_Wave.seen[i] && g_Wave.peakBy[i] > g_Wave.peakPoints)
			g_Wave.peakPoints = g_Wave.peakBy[i];
	}

	// a run played with cheats never touches the high score
	bool newHigh = false;
	if (!g_Wave.cheated && g_Wave.peakPoints > g_WaveHighScore[diff])
	{
		g_WaveHighScore[diff] = g_Wave.peakPoints;
		Wave_SaveHighScores();
		newHigh = true;
	}

	// players that took part, best points first (ties: more kills first)
	int order[WAVE_MAX_PLAYERS];
	int n = 0;
	for (int i = 1; i <= WAVE_MAX_PLAYERS; i++)
	{
		if (g_Wave.seen[i])
			order[n++] = i;
	}
	for (int a = 1; a < n; a++)
	{
		const int v = order[a];
		int b = a - 1;
		while (b >= 0 && (g_Wave.peakBy[order[b]] < g_Wave.peakBy[v] ||
							 (g_Wave.peakBy[order[b]] == g_Wave.peakBy[v] && g_Wave.killsBy[order[b]] < g_Wave.killsBy[v])))
		{
			order[b + 1] = order[b];
			b--;
		}
		order[b + 1] = v;
	}

	// top player / most kills only mean something with several players
	const bool multi = n >= 2;
	int topPts = 0, topKills = 0;
	if (multi)
	{
		if (g_Wave.peakBy[order[0]] > 0)
			topPts = order[0];
		for (int a = 0; a < n; a++)
		{
			if (g_Wave.killsBy[order[a]] > g_Wave.killsBy[topKills])
				topKills = order[a];
		}
		if (topKills > 0 && g_Wave.killsBy[topKills] == 0)
			topKills = 0;
	}

	const char* bestKillName = g_Wave.bestKillBy > 0 ? g_Wave.name[g_Wave.bestKillBy] : "";
	const char* firstDownName = (multi && g_Wave.firstDeath > 0) ? g_Wave.name[g_Wave.firstDeath] : "";
	const char* lastStandName = (multi && g_Wave.lastDeath > 0) ? g_Wave.name[g_Wave.lastDeath] : "";
	const int rows = n < WAVE_STATS_ROWS ? n : WAVE_STATS_ROWS;

	// ---- custom HUD: summary message, then one message per scoreboard row ----
	if (gmsgWaveStats != 0)
	{
		MESSAGE_BEGIN(MSG_ALL, gmsgWaveStats);
		WRITE_BYTE(0); // summary
		WRITE_BYTE(diff);
		WRITE_SHORT(g_Wave.wavesCleared);
		WRITE_SHORT(g_Wave.kills);
		WRITE_SHORT(secs);
		WRITE_LONG(g_Wave.peakPoints);
		WRITE_LONG(g_WaveHighScore[diff]);
		WRITE_BYTE(newHigh ? 1 : 0);
		WRITE_BYTE(g_Wave.cheated ? 1 : 0);
		WRITE_BYTE(rows);
		WRITE_BYTE(g_Wave.fastWave > 255 ? 255 : g_Wave.fastWave);
		WRITE_SHORT(g_Wave.fastSecs);
		WRITE_BYTE(g_Wave.slowWave > 255 ? 255 : g_Wave.slowWave);
		WRITE_SHORT(g_Wave.slowSecs);
		WRITE_LONG(g_Wave.bestKillPts);
		WRITE_STRING(bestKillName);
		WRITE_STRING(firstDownName);
		WRITE_STRING(lastStandName);
		MESSAGE_END();

		for (int a = 0; a < rows; a++)
		{
			const int i = order[a];
			int flags = 0;
			if (i == topPts)
				flags |= 1;
			if (i == topKills)
				flags |= 2;

			MESSAGE_BEGIN(MSG_ALL, gmsgWaveStats);
			WRITE_BYTE(1); // scoreboard row
			WRITE_BYTE(i); // entity index (the client highlights its own row)
			WRITE_STRING(g_Wave.name[i]);
			WRITE_LONG(g_Wave.peakBy[i]);
			WRITE_SHORT(g_Wave.killsBy[i]);
			WRITE_SHORT(g_Wave.deathsBy[i]);
			WRITE_BYTE(flags);
			MESSAGE_END();
		}
	}

	// ---- console: the full report ----
	const float mins = secs > 0 ? secs / 60.0f : 0.0f;
	const float kpm = mins > 0.0f ? g_Wave.kills / mins : 0.0f;
	const float ppm = mins > 0.0f ? g_Wave.peakPoints / mins : 0.0f;
	const float kpw = g_Wave.wavesCleared > 0 ? (float)g_Wave.kills / g_Wave.wavesCleared : 0.0f;

	char line[160];
	Wave_PrintLine("\n==================== WAVE MODE OVER ====================\n");
	sprintf(line, " Difficulty ........ %s\n", g_WaveDiff[diff].name);
	Wave_PrintLine(line);
	sprintf(line, " Waves survived .... %d (died on wave %d)\n", g_Wave.wavesCleared, g_Wave.wave);
	Wave_PrintLine(line);
	sprintf(line, " Enemies killed .... %d (%.1f per minute, %.1f per wave)\n", g_Wave.kills, kpm, kpw);
	Wave_PrintLine(line);
	sprintf(line, " Time survived ..... %d:%02d\n", secs / 60, secs % 60);
	Wave_PrintLine(line);
	sprintf(line, " Points ............ %d (%.0f per minute)\n", g_Wave.peakPoints, ppm);
	Wave_PrintLine(line);
	if (g_Wave.fastSecs > 0)
	{
		sprintf(line, " Fastest wave ...... wave %d (%d:%02d)\n", g_Wave.fastWave, g_Wave.fastSecs / 60, g_Wave.fastSecs % 60);
		Wave_PrintLine(line);
		sprintf(line, " Slowest wave ...... wave %d (%d:%02d)\n", g_Wave.slowWave, g_Wave.slowSecs / 60, g_Wave.slowSecs % 60);
		Wave_PrintLine(line);
	}
	if (g_Wave.bestKillPts > 0)
	{
		sprintf(line, " Best kill ......... +%d%s%s\n", g_Wave.bestKillPts, multi ? " by " : "", multi ? bestKillName : "");
		Wave_PrintLine(line);
	}
	if (multi)
	{
		if (topPts > 0)
		{
			sprintf(line, " Top player ........ %s (%d points)\n", g_Wave.name[topPts], g_Wave.peakBy[topPts]);
			Wave_PrintLine(line);
		}
		if (topKills > 0)
		{
			sprintf(line, " Most kills ........ %s (%d)\n", g_Wave.name[topKills], g_Wave.killsBy[topKills]);
			Wave_PrintLine(line);
		}
		if (firstDownName[0])
		{
			sprintf(line, " First down ........ %s\n", firstDownName);
			Wave_PrintLine(line);
		}
		if (lastStandName[0])
		{
			sprintf(line, " Last standing ..... %s\n", lastStandName);
			Wave_PrintLine(line);
		}
	}
	if (g_Wave.cheated)
		sprintf(line, " High score ........ %d (cheats used: this run did not count)\n", g_WaveHighScore[diff]);
	else
		sprintf(line, " High score ........ %d%s\n", g_WaveHighScore[diff], newHigh ? " (NEW!)" : "");
	Wave_PrintLine(line);

	if (multi)
	{
		Wave_PrintLine("\n  #  Player                   Points   Kills  Deaths\n");
		for (int a = 0; a < n; a++)
		{
			const int i = order[a];
			sprintf(line, " %2d  %-22.22s %7d %7d %7d\n", a + 1, g_Wave.name[i], g_Wave.peakBy[i], g_Wave.killsBy[i], g_Wave.deathsBy[i]);
			Wave_PrintLine(line);
		}
	}
	Wave_PrintLine("========================================================\n");

	// stats are showing (respawn still locked); all bots go now, the retry menu opens
	// once the stats have faded and that is when everybody gets to respawn
	Wave_ClearEnemies(true);
	g_Wave.toSpawn = 0;
	g_Wave.state = WAVE_NET_STATS;
	g_Wave.nextWaveTime = gpGlobals->time + WAVE_STATS_TIME;
	Wave_Send(true);
}

// forget everything tied to a player slot, so the next player in it starts clean
static void Wave_ClearSlot(int i)
{
	g_Wave.readyFlag[i] = false;
	g_Wave.voteFor[i] = -1;
	g_Wave.peakBy[i] = 0;
	g_Wave.killsBy[i] = 0;
	g_Wave.deathsBy[i] = 0;
	g_Wave.wasAlive[i] = false;
	g_Wave.seen[i] = false;
	g_Wave.inWave[i] = false;
	g_Wave.wavesBy[i] = 0;
	g_Wave.name[i][0] = 0;

	if (g_Wave.firstDeath == i)
		g_Wave.firstDeath = -1; // hidden, not handed to the next death
	if (g_Wave.lastDeath == i)
		g_Wave.lastDeath = 0;
	if (g_Wave.bestKillBy == i)
	{
		g_Wave.bestKillBy = 0;
		g_Wave.bestKillPts = 0;
	}

	g_Wave.sentState = -1; // resend the counts to everybody on the next frame
}

void Wave_PlayerJoined(int idx)
{
	if (idx < 1 || idx > WAVE_MAX_PLAYERS)
		return;
	g_WaveGone[idx] = false;
	Wave_ClearSlot(idx);
}

void Wave_PlayerLeft(int idx)
{
	if (idx < 1 || idx > WAVE_MAX_PLAYERS)
		return;
	g_WaveGone[idx] = true;
	Wave_ClearSlot(idx);
}

// 0 = wavemode off, 2 = wavemode active in any form (lobby / ready-up, countdown,
// waves, end stats, retry menu). Duels are refused and cancelled while it returns 2.
int Wave_DuelPhase(void)
{
	return g_Wave.state != WAVE_NET_OFF ? 2 : 0;
}

// begins wave 1 (after a short countdown) with the given difficulty
static void Wave_Start(int difficulty)
{
	// v5: a wave run started - cancel every duel before anything is spawned/teleported.
	Duel1v1_CancelAllForWave();

	Wave_LoadHighScores();
	Wave_ClearEnemies(true);
	g_Wave.locked = false; // cvars + respawn lock come when the first wave begins

	g_WaveAutoArmed = false;

	g_Wave.difficulty = difficulty;
	g_Wave.wave = 1;
	g_Wave.wavesCleared = 0;
	g_Wave.kills = 0;
	g_Wave.toSpawn = 0;
	Wave_ResetPeaks();
	g_Wave.hpScale = 1.0f;
	g_Wave.dmgScale = 1.0f;
	g_Wave.startTime = gpGlobals->time;
	g_Wave.nextWaveTime = gpGlobals->time + WAVE_START_DELAY;
	g_Wave.nextNetTime = 0;
	g_Wave.sentState = -1;
	g_Wave.state = WAVE_NET_PREP;
	Wave_ResetFlags();

	// fresh points for the session
	for (int i = 1; i <= gpGlobals->maxClients; i++)
	{
		CBaseEntity* pEnt = UTIL_PlayerByIndex(i);
		if (pEnt && pEnt->IsPlayer())
			Points_Reset((CBasePlayer*)pEnt);
	}

	Wave_Send(true);

	char msg[96];
	sprintf(msg, "Wave mode started (%s). First wave in %d seconds.\n",
		g_WaveDiff[difficulty].name, (int)WAVE_START_DELAY);
	UTIL_ClientPrintAll(HUD_PRINTCONSOLE, msg);
}

// opens the ready-up + vote lobby
static void Wave_OpenLobby()
{
	Wave_ClearEnemies(true);
	Wave_ResetFlags();

	g_WaveAutoArmed = false;

	g_Wave.difficulty = WAVE_DIFF_NORMAL;
	g_Wave.wave = 0;
	g_Wave.wavesCleared = 0;
	g_Wave.kills = 0;
	g_Wave.toSpawn = 0;
	Wave_ResetPeaks();
	g_Wave.hpScale = 1.0f;
	g_Wave.dmgScale = 1.0f;
	g_Wave.nextNetTime = 0;
	g_Wave.sentState = -1;
	g_Wave.state = WAVE_NET_LOBBY;
	g_Wave.locked = false;

	Wave_Send(true);
	UTIL_ClientPrintAll(HUD_PRINTCONSOLE,
		"Wave mode lobby: F4 = ready, 7/8/9/0 = vote easy/normal/hard/extreme\n");
}

// everyone pressed retry: no map reload (that would load the save in solo). The session
// is closed, everybody is respawned and the ready-up lobby opens again; the waves start
// once everyone is ready and the difficulty has been voted.
static void Wave_DoRetry()
{
	Wave_Stop(true);
	Wave_RespawnAllDead();
	Wave_OpenLobby();
}

// ---------------------------------------------------------------------------
// public interface
// ---------------------------------------------------------------------------

bool Wave_IsActive()
{
	// not true during the lobby or the countdown before wave 1: players can
	// still respawn there. Locks when the first wave begins.
	return g_Wave.locked;
}

bool Wave_RespawnBlocked()
{
	// lobby, countdown before wave 1, no session: free respawn
	if (!g_Wave.locked)
		return false;

	// retry menu is up: the bots are gone, everybody may respawn again
	if (g_Wave.state == WAVE_NET_RETRY)
		return false;

	// waves, pauses between waves, game over, end stats
	return Wave_LockOn();
}

// Every frame: living players always have the HEV suit. Single-player rules do not give it,
// and without it the client HUD hides weapons and ammo.
static void Wave_EnsureSuit()
{
	for (int i = 1; i <= gpGlobals->maxClients; i++)
	{
		CBaseEntity* pEnt = UTIL_PlayerByIndex(i);
		if (!Wave_IsConnected(pEnt) || !pEnt->IsAlive())
			continue;

		CBasePlayer* pPlayer = (CBasePlayer*)pEnt;
		if (!pPlayer->HasSuit())
			pPlayer->SetHasSuit(true);
	}
}

void Wave_Think()
{
	// style-bonus tracking (bhop chain, 360 spins, flicks...) runs every frame
	Wave_EnsureSuit();
	MeleeKB_Think();
	Points_Think();

	const float t = gpGlobals->time;

	// time went backwards: a new level was loaded
	if (t < g_WaveLastTime)
	{
		g_WaveAutoArmed = true;
		if (g_Wave.state != WAVE_NET_OFF)
			Wave_Stop(false);
	}
	g_WaveLastTime = t;

	// ---- no session: maybe start one automatically ----
	if (g_Wave.state == WAVE_NET_OFF)
	{
		const bool autoStart = g_WaveAutoArmed && CVAR_GET_FLOAT("ss_wave_auto") > 0;

		if (autoStart && Wave_AnyPlayerAlive())
			Wave_OpenLobby();
		return;
	}

	int total = 0, ready = 0;

	// ---- lobby ----
	if (g_Wave.state == WAVE_NET_LOBBY)
	{
		Wave_CountReady(total, ready, NULL);
		if (total > 0 && ready == total)
		{
			// everyone is ready: wait here until sv_cheats is 0
			if (CVAR_GET_FLOAT("sv_cheats") <= 0)
			{
				Wave_Start(Wave_TallyVotes());
				return;
			}
		}
		Wave_Send(false);
		return;
	}

	// ---- end stats showing ----
	if (g_Wave.state == WAVE_NET_STATS)
	{
		Wave_SpectateDead();
		if (t >= g_Wave.nextWaveTime)
		{
			Wave_ResetFlags();
			Wave_ClearEnemies(true); // safety: no bot survives into the retry menu
			g_Wave.state = WAVE_NET_RETRY;
			Wave_RespawnAllDead(); // respawn is open from now on, bring everybody back
			Wave_Send(true);
		}
		else
		{
			Wave_Send(false);
		}
		return;
	}

	// ---- retry menu ----
	if (g_Wave.state == WAVE_NET_RETRY)
	{
		Wave_CountReady(total, ready, NULL);
		if (total > 0 && ready == total)
		{
			Wave_DoRetry();
			return;
		}
		Wave_Send(false);
		return;
	}

	// ---- PREP / ACTIVE ----
	Wave_SamplePoints();

	// cheats switched on during the run (the lobby already refuses to start with them on)
	if (!g_Wave.cheated && CVAR_GET_FLOAT("sv_cheats") > 0)
		Wave_FlagCheats();

	const bool lockedOut = g_Wave.locked && Wave_LockOn();
	if (lockedOut)
		Wave_SpectateDead();

	// before the first wave nobody can lose: players may still be respawning.
	// With ss_wave_respawn_lock 0 players come back by themselves, so no game over either.
	if (lockedOut && !Wave_AnyPlayerAlive())
	{
		Wave_GameOver();
		return;
	}

	Wave_UpdateDrops();
	int alive = Wave_ReapEnemies();

	if (g_Wave.state == WAVE_NET_PREP)
	{
		if (t >= g_Wave.nextWaveTime)
		{
			// wave 1: wait until someone is actually alive (they may be respawning)
			if (!g_Wave.locked && !Wave_AnyPlayerAlive())
				g_Wave.nextWaveTime = t + 1.0f;
			else
				Wave_BeginWave();
		}
	}
	else
	{
		if (g_Wave.toSpawn > 0)
		{
			if (alive < WAVE_MAX_ALIVE && t >= g_Wave.nextSpawnTime)
			{
				int slot = -1;
				for (int i = 0; i < WAVE_MAX_ALIVE; i++)
				{
					if (!g_Wave.used[i])
					{
						slot = i;
						break;
					}
				}

				if (slot >= 0 && Wave_SpawnEnemy(slot))
				{
					g_Wave.toSpawn--;
					g_Wave.nextSpawnTime = t + g_WaveDiff[g_Wave.difficulty].spawnInterval;
				}
				else
				{
					g_Wave.nextSpawnTime = t + 0.25f; // blocked spawns, retry soon
				}
			}
		}
		else if (alive == 0)
		{
			Wave_Cleared();
		}

		if (t >= g_Wave.nextAlertTime)
		{
			Wave_AlertEnemies();
			g_Wave.nextAlertTime = t + WAVE_ALERT_INTERVAL;
		}
	}

	Wave_Send(false);
}

void Wave_Precache()
{
	UTIL_PrecacheOther("monster_human_grunt");
	UTIL_PrecacheOther("ammo_sniper");
}

// ---------------------------------------------------------------------------
// client commands (from ClientCommand in client.cpp)
// ---------------------------------------------------------------------------

void Wave_ClientReady(CBasePlayer* pPlayer)
{
	if (g_Wave.state != WAVE_NET_LOBBY)
		return;
	int idx = Wave_SlotOf(pPlayer);
	if (idx == 0)
		return;

	g_Wave.readyFlag[idx] = true;
	Wave_Send(true);
}

void Wave_ClientVote(CBasePlayer* pPlayer, int difficulty)
{
	if (g_Wave.state != WAVE_NET_LOBBY)
		return;
	if (difficulty < 0 || difficulty >= WAVE_DIFF_COUNT)
		return;
	int idx = Wave_SlotOf(pPlayer);
	if (idx == 0)
		return;

	g_Wave.voteFor[idx] = difficulty;
	Wave_Send(true);
}

void Wave_ClientRetry(CBasePlayer* pPlayer)
{
	if (g_Wave.state != WAVE_NET_RETRY)
		return;
	int idx = Wave_SlotOf(pPlayer);
	if (idx == 0)
		return;

	g_Wave.readyFlag[idx] = true;
	Wave_Send(true);
}

// ---------------------------------------------------------------------------
// console commands
// ---------------------------------------------------------------------------

static void Wave_PrintUsage()
{
	ALERT(at_console, "usage: ss_wave_start [easy|normal|hard|extreme]  (no argument = ready-up lobby)\n");
}

static void Wave_StartCmd()
{
	if (!Wave_AnyPlayerAlive())
	{
		ALERT(at_console, "ss_wave_start: no living player\n");
		return;
	}

	// no argument: open the ready-up / vote lobby
	if (CMD_ARGC() < 2)
	{
		Wave_OpenLobby();
		return;
	}

	const char* arg = CMD_ARGV(1);
	int diff = -1;
	for (int i = 0; i < WAVE_DIFF_COUNT; i++)
	{
		if (Wave_StrEqNoCase(arg, g_WaveDiff[i].name))
		{
			diff = i;
			break;
		}
	}

	if (diff < 0)
	{
		Wave_PrintUsage();
		return;
	}

	Wave_Start(diff);
}

static void Wave_StopCmd()
{
	if (g_Wave.state == WAVE_NET_OFF)
	{
		ALERT(at_console, "wave mode is not running\n");
		return;
	}
	g_WaveAutoArmed = false;
	Wave_Stop(true);
	ALERT(at_console, "wave mode stopped\n");
}

// ss_dllinfo: prints the full path and write time of the hl.dll that is REALLY loaded
// (also printed once when the DLL loads). Settles every "is it running the old DLL?" doubt.
#ifdef _WIN32
// windows.h is not available in this translation unit (and including it next to the SDK headers
// invites macro clashes), so the few kernel32 calls needed are declared by hand.
struct SSFileTime
{
	unsigned long low, high;
};
struct SSSystemTime
{
	unsigned short year, month, dayOfWeek, day, hour, minute, second, ms;
};
struct SSFileAttr
{
	unsigned long attrs;
	SSFileTime creation, access, written;
	unsigned long sizeHigh, sizeLow;
};

extern "C" {
__declspec(dllimport) int __stdcall GetModuleHandleExA(unsigned long dwFlags, const char* lpModuleName, void** phModule);
__declspec(dllimport) unsigned long __stdcall GetModuleFileNameA(void* hModule, char* lpFilename, unsigned long nSize);
__declspec(dllimport) int __stdcall GetFileAttributesExA(const char* lpFileName, int fInfoLevelId, void* lpFileInformation);
__declspec(dllimport) int __stdcall FileTimeToLocalFileTime(const SSFileTime* lpFileTime, SSFileTime* lpLocalFileTime);
__declspec(dllimport) int __stdcall FileTimeToSystemTime(const SSFileTime* lpFileTime, SSSystemTime* lpSystemTime);
}
#endif

static void Wave_DllInfoCmd()
{
#ifdef _WIN32
	void* hMod = 0;
	// 0x4 = FROM_ADDRESS (find the module that contains this function), 0x2 = UNCHANGED_REFCOUNT
	if (GetModuleHandleExA(0x4 | 0x2, (const char*)&Wave_DllInfoCmd, &hMod))
	{
		char path[260];
		path[0] = 0;
		GetModuleFileNameA(hMod, path, sizeof(path));

		SSFileAttr fad;
		memset(&fad, 0, sizeof(fad));
		if (GetFileAttributesExA(path, 0, &fad)) // 0 = GetFileExInfoStandard
		{
			SSFileTime local;
			SSSystemTime st;
			memset(&local, 0, sizeof(local));
			memset(&st, 0, sizeof(st));
			FileTimeToLocalFileTime(&fad.written, &local);
			FileTimeToSystemTime(&local, &st);
			ALERT(at_console, "[sourcesurge] server dll: %s\n[sourcesurge] file written %02d/%02d/%04d %02d:%02d:%02d, wave.cpp compiled %s %s\n",
				path, (int)st.day, (int)st.month, (int)st.year, (int)st.hour, (int)st.minute, (int)st.second, __DATE__, __TIME__);
			return;
		}
		ALERT(at_console, "[sourcesurge] server dll: %s\n", path);
		return;
	}
#endif
	ALERT(at_console, "[sourcesurge] wave.cpp compiled %s %s\n", __DATE__, __TIME__);
}

void Wave_Init()
{
	SSResults_Init();

	CVAR_REGISTER(&g_cvWaveAuto);
	CVAR_REGISTER(&g_cvWaveRespawnLock);

	// char arrays: works whether the engine header wants char* or const char*
	static char cmdStart[] = "ss_wave_start";
	static char cmdStartAlias[] = "ss_wavemode_start";
	static char cmdStop[] = "ss_wave_stop";

	g_engfuncs.pfnAddServerCommand(cmdStart, Wave_StartCmd);
	g_engfuncs.pfnAddServerCommand(cmdStartAlias, Wave_StartCmd);
	g_engfuncs.pfnAddServerCommand(cmdStop, Wave_StopCmd);

	static char cmdInfo[] = "ss_dllinfo";
	g_engfuncs.pfnAddServerCommand(cmdInfo, Wave_DllInfoCmd);
	Wave_DllInfoCmd(); // also once at load

	Wave_ClearEnemies(false);
	Wave_ResetFlags();
	g_Wave.state = WAVE_NET_OFF;
	g_Wave.sentState = -1;
}