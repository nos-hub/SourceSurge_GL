// ---------------------------------------------------------------------------
// Source Surge - 1v1 mode (server side), v4
//
//  v4 = v3 + MULTIPLE SIMULTANEOUS DUELS + SOUND ISOLATION + CLIENT SIDE POSITIONAL SPAWN SOUND
//
//  Flow (per duel, up to MAX_DUELS at the same time)
//   * Any player not in a duel can start one: "1v1_challenge <player index>" (menu: Duel tab). The challenger is
//     the duel OWNER and the only one who can change THAT duel's options. Every duel has its own settings
//     (copied from the ss_1v1_* cvars when the duel is created; the cvars are only the defaults for new duels).
//   * LOBBY (DUEL_WAITING): both duelists see the menu, both must READY. Not ghosted yet.
//   * MATCH (COUNTDOWN / LIVE / ENDED): GHOST MODE. Every duel is its own "world": its two players only see,
//     hear, hit and collide with each other. Everybody who is not in a match is a third "world" (the outside).
//   * End of the match: results (8 s), then both duelists are KILLED to fully reset them, ghost mode ends for
//     them, the duel returns to its lobby (rematch with READY, or CANCEL DUEL).
//
//  Sound isolation
//   * Sounds emitted by players (or things they own) never go through the engine broadcast while a ghost duel is
//     running: they are sent as "DuelSound" messages only to the clients of the same world, and played there.
//     This is done by wrapping g_engfuncs.pfnEmitSound (all DLL sounds) and playermove->PM_PlaySound (footsteps).
//   * The respawn sound is a "DuelSound" message with the spawn position, sent to both duelists, played client side
//     as a positional sound.
//   * Client events (weapon fire etc.) are filtered client side, see GHOST_MODE.md.
//
//  ss_1v1_mode 0  DUEL: first to the kill limit. A dead player picks the respawn spot on a free top-down camera.
//  ss_1v1_mode 1  HIDE & SEEK: only the hider's clock ticks, the seeker killing the hider swaps the roles, the killed
//                 player respawns automatically where he died, first clock to 0 wins.
//
//  MERGE NOTE: if you changed v3 of this file to make it compile, diff first and keep those fixes.
// ---------------------------------------------------------------------------
#include "extdll.h"
#include "util.h"
#include "cbase.h"
#include "player.h"
#include "weapons.h"
#include "gamerules.h"
#include "pm_defs.h"
#include "duel1v1_shared.h"
#include "ss_results.h"
#include "duel1v1.h"

#include <math.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif

#define MAX_DUELS 16

// Implemented in wave.cpp (v5). 0 = no wave activity, 1 = wave ready-up sequence, 2 = a wave run is in progress.
extern int Wave_DuelPhase(void);
extern void respawn(entvars_t *pev, bool fCopyCorpse);

// ------------------------------------------------------------------ state ---
static int gmsgDuelState = 0;
static int gmsgDuelCfg   = 0;
static int gmsgDuelSound = 0;
static int gmsgDuelGhost = 0;

struct Duel
{
	bool  used;
	int   state;                  // DUEL_WAITING .. DUEL_ENDED
	int   duelist[2];             // edict indices, [0] = owner (the player who started the duel)
	int   owner;
	int   winner;                 // edict index, 0 = draw / none
	float stateEnd;
	float matchStart;
	int   hider;                  // hide & seek: edict index of the current hider
	float opt[DUEL_MAX_OPTS];     // this duel's settings, same order as g_Duel1v1Opts[]
	char  weapons[256];           // whitelist (comma separated classnames)
	char  hiderWeapons[256];      // hide & seek: hider whitelist
	bool  cfgDirty;
	float nextCfg;
	// ranking, captured when the match goes live (a leaver can no longer be asked)
	bool  ranked;
	char  ssId[2][SS_PLAYERID_LEN];
	char  ssName[2][32];
};

static Duel g_duels[MAX_DUELS];
static int  g_arena[33];          // 0 = not in a duel, else duel index + 1
static int  g_nGhost = 0;         // number of duels currently in ghost mode (fast path for the hooks)

// per player data (indexed by edict index)
static bool   g_ready[33];
static int    g_score[33];
static bool   g_choosing[33];     // duel mode: dead and picking a spot
static float  g_pickStart[33];
static float  g_godUntil[33];
static Vector g_camOrg[33];
static float  g_camTime[33];
static bool   g_camValid[33];
static float  g_hnsTime[33];      // hide & seek: seconds left on each player's hider clock
static float  g_respawnAt[33];    // hide & seek: > 0 while waiting for the automatic respawn
static Vector g_deathPos[33];
static bool   g_applyRole[33];    // re-apply the role loadout next frame (after a role swap)

static float  g_nextState  = 0;
static float  g_nextGhost  = 0;
static float  g_lastThink  = 0;
static bool   g_ghostDirty = true;
static bool   g_inSpawn    = false;   // true while the mod's own Spawn() gives its default items

// spawn sound (name captured at precache time)
static char   g_sndName[96] = "";

// engine hooks (sound isolation)
typedef void (*EmitSoundFn)(edict_t *, int, const char *, float, float, int, int);
typedef void (*PMPlaySoundFn)(int, const char *, float, float, int, int);
static EmitSoundFn   g_origEmitSound  = NULL;
static PMPlaySoundFn g_origPMPlaySound = NULL;
static playermove_t *g_pmHooked = NULL;

static cvar_t g_cvars[DUEL_MAX_OPTS];
static cvar_t g_cvEnable        = { "ss_1v1",                   "1",                     FCVAR_SERVER };
static cvar_t g_cvWeapons       = { "ss_1v1_weapons",           DUEL_DEFAULT_WEAPONS,    FCVAR_SERVER };
static cvar_t g_cvHiderWeapons  = { "ss_1v1_hns_hider_weapons", "weapon_camera",         FCVAR_SERVER };
static cvar_t g_cvSound         = { "ss_1v1_spawnsound",        DUEL_DEFAULT_SPAWNSOUND, FCVAR_SERVER };
static cvar_t g_cvDebug         = { "ss_1v1_debug",             "0" };

// ---------------------------------------------------------------- helpers ---
static inline float CF(const char *name) { return CVAR_GET_FLOAT(name); }

static CBasePlayer *PlayerByIdx(int idx)
{
	if (idx < 1 || idx > gpGlobals->maxClients || idx > 32)
		return NULL;
	CBaseEntity *pEnt = UTIL_PlayerByIndex(idx);
	if (!pEnt || !pEnt->IsPlayer())
		return NULL;
	if (!STRING(pEnt->pev->netname)[0])
		return NULL;
	return (CBasePlayer *)pEnt;
}

static bool IsHuman(CBasePlayer *p)
{
	return p && !(p->pev->flags & FL_FAKECLIENT);
}

static Duel *DuelOf(int idx)
{
	if (idx < 1 || idx > 32) return NULL;
	const int a = g_arena[idx];
	if (a < 1 || a > MAX_DUELS) return NULL;
	Duel *d = &g_duels[a - 1];
	return d->used ? d : NULL;
}

static bool GhostOn(const Duel *d)
{
	return d && d->used && (d->state == DUEL_COUNTDOWN || d->state == DUEL_LIVE || d->state == DUEL_ENDED);
}

static int OtherOf(const Duel *d, int idx)
{
	if (!d) return 0;
	if (idx == d->duelist[0]) return d->duelist[1];
	if (idx == d->duelist[1]) return d->duelist[0];
	return 0;
}

static int OptIdx(const char *name)
{
	for (int i = 0; i < DUEL_NUM_OPTS; i++)
		if (!strcmp(g_Duel1v1Opts[i].cvar, name))
			return i;
	return -1;
}

static float Opt(const Duel &d, const char *name)
{
	const int i = OptIdx(name);
	return i >= 0 ? d.opt[i] : 0.0f;
}

static bool Hns(const Duel &d)
{
	return Opt(d, "ss_1v1_mode") >= 1.0f;
}

static void FixRespawnBounds(Duel &d)
{
	const int imin = OptIdx("ss_1v1_respawn_min"), imax = OptIdx("ss_1v1_respawn_max");
	if (imin >= 0 && imax >= 0 && d.opt[imax] < d.opt[imin] + 64.0f)
		d.opt[imax] = d.opt[imin] + 64.0f;
}

static void ClearPlayerData(int idx)
{
	if (idx < 1 || idx > 32) return;
	g_ready[idx] = false;
	g_score[idx] = 0;
	g_choosing[idx] = false;
	g_godUntil[idx] = 0;
	g_camValid[idx] = false;
	g_camTime[idx] = 0;
	g_hnsTime[idx] = 0;
	g_respawnAt[idx] = 0;
	g_applyRole[idx] = false;
}

static void RecountGhost(void)
{
	int n = 0;
	for (int i = 0; i < MAX_DUELS; i++)
		if (GhostOn(&g_duels[i]))
			n++;
	if (n != g_nGhost)
		g_ghostDirty = true;
	g_nGhost = n;
}

// ---- ghost groups --------------------------------------------------------
// -1 = not related to a player (world, doors, monsters...) -> never filtered
//  0 = a player outside of any running match, or an entity owned by one
// >0 = the arena (duel index + 1) of a player in a running match, or an entity owned by one
static int GhostGroup(edict_t *e)
{
	int pi = 0;
	bool monster = false;
	edict_t *cur = e;
	for (int depth = 0; depth < 3 && !FNullEnt(cur); depth++)
	{
		if (cur->v.flags & FL_CLIENT)
		{
			pi = ENTINDEX(cur);
			break;
		}
		if (cur->v.flags & FL_MONSTER)
			monster = true;
		cur = cur->v.owner;
	}
	if (pi >= 1 && pi <= 32)
	{
		const Duel *d = DuelOf(pi);
		return GhostOn(d) ? g_arena[pi] : 0;
	}
	return monster ? 0 : -1; // wave bots / monsters live in the outside world
}

static bool Separated(edict_t *a, edict_t *b)
{
	const int ga = GhostGroup(a);
	if (ga < 0) return false;
	const int gb = GhostGroup(b);
	return gb >= 0 && ga != gb;
}

// ---- player vs player collision (v5 semiclip) ----
static bool g_scActive[33];
static int  g_scSolid[33];

void Duel1v1_SemiclipEnd(void)
{
	for (int i = 1; i <= 32; i++)
	{
		if (!g_scActive[i]) continue;
		g_scActive[i] = false;
		edict_t *e = INDEXENT(i);
		if (!FNullEnt(e))
			e->v.solid = g_scSolid[i];
	}
}

// While player 'mover' is processed (PreThink .. PostThink, which includes his movement AND his weapon code),
// the players of the other worlds are not solid for him.
void Duel1v1_SemiclipBegin(CBasePlayer *mover)
{
	if (g_nGhost == 0 || !mover)
		return;
	Duel1v1_SemiclipEnd();
	edict_t *me = mover->edict();
	for (int i = 1; i <= gpGlobals->maxClients && i <= 32; i++)
	{
		edict_t *e = INDEXENT(i);
		if (FNullEnt(e) || e == me || !(e->v.flags & FL_CLIENT) || e->v.solid == SOLID_NOT)
			continue;
		if (!Separated(me, e))
			continue;
		g_scSolid[i] = e->v.solid;
		g_scActive[i] = true;
		e->v.solid = SOLID_NOT;
	}
}

// ---- weapon lists --------------------------------------------------------
static bool ListHasIn(const char *list, const char *classname)
{
	const char *p = list;
	const size_t n = strlen(classname);
	while (*p)
	{
		while (*p == ',' || *p == ' ') p++;
		const char *e = p;
		while (*e && *e != ',' && *e != ' ') e++;
		if ((size_t)(e - p) == n && !strncmp(p, classname, n))
			return true;
		p = e;
	}
	return false;
}

// The weapon list that applies to this duelist right now.
static const char *RoleList(const Duel &d, int idx)
{
	if (Hns(d) && idx == d.hider)
		return d.hiderWeapons;
	return d.weapons;
}

static void SetWeaponAllowed(Duel &d, const char *classname, bool on)
{
	char out[256];
	out[0] = 0;
	for (int i = 0; i < DUEL_NUM_WEAPONS; i++)
	{
		const char *c = g_Duel1v1Weapons[i].classname;
		const bool allow = !strcmp(c, classname) ? on : ListHasIn(d.weapons, c);
		if (!allow) continue;
		if (out[0]) strncat(out, ",", sizeof(out) - strlen(out) - 1);
		strncat(out, c, sizeof(out) - strlen(out) - 1);
	}
	strncpy(d.weapons, out, sizeof(d.weapons) - 1);
	d.weapons[sizeof(d.weapons) - 1] = 0;
}

// ------------------------------------------------------------- public api ---
// Duels are allowed on this server (ss_1v1, default 1).
bool Duel1v1_Active(void)
{
	return CF("ss_1v1") != 0;
}

// True while a dead duelist must NOT be able to respawn on its own:
// duel mode (picking a spot) or hide & seek (waiting for the automatic respawn).
bool Duel1v1_IsChoosing(CBasePlayer *p)
{
	if (!p || !Duel1v1_Active())
		return false;
	const int idx = ENTINDEX(p->edict());
	const Duel *d = DuelOf(idx);
	if (!d || d->state != DUEL_LIVE)
		return false;
	return g_choosing[idx] || g_respawnAt[idx] > 0.0f;
}

// DEPRECATED, always true. Switch the hooks to Duel1v1_PlayerMayHave().
bool Duel1v1_WeaponAllowed(const char *classname)
{
	(void)classname;
	return true;
}

// Weapon rules only apply to duelists while their match is on (countdown / live / results).
bool Duel1v1_PlayerMayHave(CBasePlayer *p, const char *classname)
{
	if (g_inSpawn || g_nGhost == 0 || !p)
		return true;
	if (strncmp(classname, "weapon_", 7) != 0)
		return true; // ammo_*, item_* etc. are not our business
	const int idx = ENTINDEX(p->edict());
	const Duel *d = DuelOf(idx);
	if (!GhostOn(d))
		return true;
	return ListHasIn(RoleList(*d, idx), classname);
}

bool Duel1v1_GetPVSOrigin(edict_t *pClient, Vector &outOrigin)
{
	if (!pClient || g_nGhost == 0)
		return false;
	const int idx = ENTINDEX(pClient);
	if (idx < 1 || idx > 32 || !g_choosing[idx])
		return false;
	const Duel *d = DuelOf(idx);
	if (!d || d->state != DUEL_LIVE)
		return false;
	CBasePlayer *pe = PlayerByIdx(OtherOf(d, idx));
	if (!pe)
		return false;

	// Default: what the enemy can see (always sensible, the ring is centered on them).
	outOrigin = pe->pev->origin;

	// If the free camera is inside playable space, use it so entities around it are networked.
	if (g_camValid[idx] && gpGlobals->time - g_camTime[idx] < 0.5f &&
	    POINT_CONTENTS(g_camOrg[idx]) == CONTENTS_EMPTY)
	{
		outOrigin = g_camOrg[idx];
	}
	return true;
}

void Duel1v1_Precache(void)
{
	g_sndName[0] = 0;
	const char *s = CVAR_GET_STRING("ss_1v1_spawnsound");
	if (s && s[0] && strlen(s) < sizeof(g_sndName))
	{
		strcpy(g_sndName, s);
		PRECACHE_SOUND((char *)g_sndName);
	}
}

// ---- ghost mode hooks ----
bool Duel1v1_Separated(edict_t *a, edict_t *b)
{
	return g_nGhost > 0 && Separated(a, b);
}

// AddToFullPack: do not send ent to host when they are in different worlds.
bool Duel1v1_HideEntity(edict_t *ent, edict_t *host)
{
	return g_nGhost > 0 && Separated(ent, host);
}

// ShouldCollide: players and their projectiles/bullets/melee traces pass through the other worlds.
bool Duel1v1_ShouldCollide(edict_t *pentTouched, edict_t *pentOther)
{
	return !(g_nGhost > 0 && Separated(pentTouched, pentOther));
}

// CBasePlayer::TakeDamage / CBaseMonster::TakeDamage: return false to ignore the damage completely.
bool Duel1v1_AllowDamage(CBaseEntity *victim, entvars_t *pevInflictor, entvars_t *pevAttacker)
{
	if (g_nGhost == 0 || !victim)
		return true;

	const int gv = GhostGroup(victim->edict());
	if (gv < 0)
		return true;

	int ga = pevAttacker ? GhostGroup(ENT(pevAttacker)) : -1;
	if (ga < 0 && pevInflictor)
		ga = GhostGroup(ENT(pevInflictor));
	if (ga >= 0)
		return ga == gv; // a player/monster (or something owned by one) is behind the damage: same world only

	return true; // world damage (falls, hazards) is fine
}

// ---------------------------------------------------------- sound routing ---
static inline int ClampByte(float v)
{
	const int i = (int)v;
	return i < 0 ? 0 : (i > 255 ? 255 : i);
}

static void SendSoundTo(CBasePlayer *r, int srcEnt, const Vector &org, int channel, const char *sample,
                        float volume, float attenuation, int flags, int pitch)
{
	if (!gmsgDuelSound || !r || (r->pev->flags & FL_FAKECLIENT) || !sample)
		return;
	MESSAGE_BEGIN(MSG_ONE_UNRELIABLE, gmsgDuelSound, NULL, r->pev);
		WRITE_SHORT(srcEnt);
		WRITE_LONG((int)(org.x * 8.0f));
		WRITE_LONG((int)(org.y * 8.0f));
		WRITE_LONG((int)(org.z * 8.0f));
		WRITE_BYTE(channel & 0xFF);
		WRITE_BYTE(ClampByte(volume * 255.0f));
		WRITE_BYTE(ClampByte(attenuation * 50.0f));
		WRITE_BYTE(pitch & 0xFF);
		WRITE_SHORT(flags & 0xFFFF);
		WRITE_STRING(sample);
	MESSAGE_END();
}

// Sound of a player (or of something he owns) while a ghost duel runs: instead of the engine broadcast the sound
// goes only to the clients of the same world, which play it themselves. Returns true if it was routed.
static bool RouteSound(edict_t *entity, int channel, const char *sample, float volume, float attenuation, int fFlags, int pitch)
{
	if (g_nGhost == 0 || FNullEnt(entity) || !sample)
		return false;
	const int grp = GhostGroup(entity);
	if (grp < 0)
		return false; // world / monster sounds stay global

	Vector org = entity->v.origin;
	if (!(entity->v.flags & FL_CLIENT) && org == Vector(0, 0, 0))
		org = (entity->v.absmin + entity->v.absmax) * 0.5f;

	const float maxd = attenuation > 0.0f ? (1000.0f / attenuation) + 300.0f : 1.0e9f;
	const int srcIdx = ENTINDEX(entity);

	for (int i = 1; i <= gpGlobals->maxClients && i <= 32; i++)
	{
		CBasePlayer *r = PlayerByIdx(i);
		if (!r || (r->pev->flags & FL_FAKECLIENT))
			continue;
		if (GhostGroup(r->edict()) != grp)
			continue;
		if (r->edict() != entity && (r->pev->origin - org).Length() > maxd)
			continue; // too far to be audible, do not waste a message
		SendSoundTo(r, srcIdx, org, channel, sample, volume, attenuation, fFlags, pitch);
	}
	return true;
}

static void Duel_EmitSound(edict_t *entity, int channel, const char *sample, float volume, float attenuation, int fFlags, int pitch)
{
	if (RouteSound(entity, channel, sample, volume, attenuation, fFlags, pitch))
		return;
	g_origEmitSound(entity, channel, sample, volume, attenuation, fFlags, pitch);
}

// pmove sounds (footsteps, jump/land, water) come from the engine's pmove callback, not from EMIT_SOUND.
static void Duel_PMPlaySound(int channel, const char *sample, float volume, float attenuation, int fFlags, int pitch)
{
	if (g_nGhost > 0 && g_pmHooked)
	{
		edict_t *e = INDEXENT(g_pmHooked->player_index + 1);
		if (RouteSound(e, channel, sample, volume, attenuation, fFlags, pitch))
			return;
	}
	g_origPMPlaySound(channel, sample, volume, attenuation, fFlags, pitch);
}

// Call from PM_Move (server side only), see GHOST_MODE.md.
extern "C" void Duel1v1_HookPM(struct playermove_s *ppmove)
{
	if (!ppmove || ppmove->PM_PlaySound == Duel_PMPlaySound)
		return;
	g_origPMPlaySound = ppmove->PM_PlaySound;
	g_pmHooked = ppmove;
	ppmove->PM_PlaySound = Duel_PMPlaySound;
}

// ----------------------------------------------------------- spawn logic ---
static void GiveLoadout(Duel &d, CBasePlayer *p)
{
	p->RemoveAllItems(FALSE); // keep the suit
	const char *list = RoleList(d, ENTINDEX(p->edict()));

	const char *first = NULL;
	for (int i = 0; i < DUEL_NUM_WEAPONS; i++)
	{
		const char *c = g_Duel1v1Weapons[i].classname;
		if (!ListHasIn(list, c)) continue;
		p->GiveNamedItem(c);
		if (!first) first = c;
	}

	if (Opt(d, "ss_1v1_fullammo") != 0.0f)
	{
		for (int i = 0; i < MAX_ITEM_TYPES; i++)
		{
			for (CBasePlayerItem *it = p->m_rgpPlayerItems[i]; it; it = it->m_pNext)
			{
				ItemInfo II;
				memset(&II, 0, sizeof(II));
				if (!it->GetItemInfo(&II))
					continue;
				if (II.pszAmmo1 && II.iMaxAmmo1 > 0)
					p->GiveAmmo(II.iMaxAmmo1, II.pszAmmo1, II.iMaxAmmo1);
				if (II.pszAmmo2 && II.iMaxAmmo2 > 0)
					p->GiveAmmo(II.iMaxAmmo2, II.pszAmmo2, II.iMaxAmmo2);
			}
		}
	}

	if (first)
		p->SelectItem(first);
}

// Remove every weapon that is not on this player's list. Called ONCE per respawn / match start / role swap,
// never periodically (deleting weapons repeatedly can trigger the mod's own re-give code).
static void EnforceWeapons(Duel &d, CBasePlayer *p)
{
	if (!p || !p->IsAlive() || g_inSpawn)
		return;
	const char *list = RoleList(d, ENTINDEX(p->edict()));

	bool removedActive = false;
	for (int i = 0; i < MAX_ITEM_TYPES; i++)
	{
		CBasePlayerItem *it = p->m_rgpPlayerItems[i];
		while (it)
		{
			CBasePlayerItem *next = it->m_pNext; // grab before DestroyItem unlinks it
			if (!ListHasIn(list, STRING(it->pev->classname)))
			{
				if (it == p->m_pActiveItem)
					removedActive = true;
				it->DestroyItem();
			}
			it = next;
		}
	}

	if (removedActive || !p->m_pActiveItem)
	{
		for (int i = 0; i < DUEL_NUM_WEAPONS; i++)
		{
			const char *c = g_Duel1v1Weapons[i].classname;
			if (ListHasIn(list, c) && p->HasNamedPlayerItem(c))
			{
				p->SelectItem(c);
				break;
			}
		}
	}
}

static void BeginGod(Duel &d, CBasePlayer *p)
{
	const float t = Opt(d, "ss_1v1_godtime");
	if (t <= 0.0f)
		return;
	const int idx = ENTINDEX(p->edict());
	g_godUntil[idx] = gpGlobals->time + t;
	p->pev->takedamage = DAMAGE_NO;
	p->pev->renderfx   = kRenderFxGlowShell;
	p->pev->renderamt  = 12;
	p->pev->rendercolor = Vector(90, 160, 255);
}

static void EndGod(CBasePlayer *p)
{
	const int idx = ENTINDEX(p->edict());
	g_godUntil[idx] = 0;
	if (p->IsAlive())
		p->pev->takedamage = DAMAGE_AIM;
	p->pev->renderfx  = kRenderFxNone;
	p->pev->renderamt = 255;
	p->pev->rendercolor = Vector(0, 0, 0);
}

// Lobby (duel menu open): both duelists are invincible and cannot shoot until the duel starts or is cancelled.
static void LobbyProtect(CBasePlayer *p)
{
	if (!p->IsAlive())
		return;
	p->pev->takedamage = DAMAGE_NO;
	p->pev->renderfx   = kRenderFxGlowShell;
	p->pev->renderamt  = 8;
	p->pev->rendercolor = Vector(120, 200, 255);
	p->m_flNextAttack  = UTIL_WeaponTimeBase() + 0.3f; // blocks every weapon (server and client prediction)
}

// Leave ghost mode for this player (monsters can target him again, godmode glow off).
static void ClearGhostState(CBasePlayer *p)
{
	p->pev->flags &= ~FL_NOTARGET;
	EndGod(p);
	p->m_flNextAttack = UTIL_WeaponTimeBase(); // leaving the lobby must give the weapons back
}

// Reset a player completely (same as typing "kill").
static void KillPlayer(CBasePlayer *p)
{
	if (!p || !p->IsAlive())
		return;
	p->pev->health = 0;
	p->Killed(p->pev, GIB_NEVER);
}

// Respawn sound, positional and played CLIENT SIDE: the spawn position is sent to both duelists
// ("DuelSound" message), each client plays it at that position, so the opponent hears where you appeared.
// Nobody else receives it.
static void PlaySpawnSound(Duel &d, CBasePlayer *p)
{
	if (!g_sndName[0])
		return;
	const float vol = Opt(d, "ss_1v1_spawnsound_vol");
	if (vol <= 0.0f)
		return;
	for (int k = 0; k < 2; k++)
	{
		CBasePlayer *r = PlayerByIdx(d.duelist[k]);
		if (r)
			SendSoundTo(r, 0, p->pev->origin, CHAN_AUTO, g_sndName, vol > 1.0f ? 1.0f : vol, ATTN_NORM, 0, PITCH_NORM);
	}
}

// Respawn a duelist. at == NULL uses a normal map spawn point.
static void DoRespawn(Duel &d, CBasePlayer *p, const Vector *at)
{
	const int idx = ENTINDEX(p->edict());
	CBasePlayer *pe = PlayerByIdx(OtherOf(&d, idx));

	if (g_cvDebug.value > 0)
		ALERT(at_console, "[1v1] DoRespawn idx %d: entities before %d\n", idx, NUMBER_OF_ENTITIES());

	g_inSpawn = true;      // the mod's PlayerSpawn may give default items, let it (we wipe them next)
	p->Spawn();
	g_inSpawn = false;

	p->pev->renderfx  = kRenderFxNone;
	p->pev->takedamage = DAMAGE_AIM;
	if (GhostOn(&d))
		p->pev->flags |= FL_NOTARGET; // Spawn() clears the flags, monsters/bots must not target a ghost
	GiveLoadout(d, p);

	if (at)
	{
		UTIL_SetOrigin(p->pev, *at);
		p->pev->velocity = Vector(0, 0, 0);
		if (pe)
		{
			Vector dir = pe->pev->origin - *at;
			Vector a = UTIL_VecToAngles(dir);
			a.x = 0;
			a.z = 0;
			p->pev->angles  = a;
			p->pev->v_angle = a;
			p->pev->fixangle = TRUE;
		}
	}
	EnforceWeapons(d, p);
	PlaySpawnSound(d, p);

	g_choosing[idx]  = false;
	g_respawnAt[idx] = 0;
	g_godUntil[idx]  = 0;

	if (g_cvDebug.value > 0)
		ALERT(at_console, "[1v1] DoRespawn idx %d: entities after %d\n", idx, NUMBER_OF_ENTITIES());
}

static bool InHazardTrigger(const Vector &p)
{
	static const char *kClasses[] = { "trigger_hurt", "trigger_teleport", "trigger_changelevel", NULL };
	for (int i = 0; kClasses[i]; i++)
	{
		edict_t *pent = FIND_ENTITY_BY_CLASSNAME(NULL, kClasses[i]);
		while (!FNullEnt(pent))
		{
			const Vector &mn = pent->v.absmin;
			const Vector &mx = pent->v.absmax;
			if (p.x >= mn.x && p.x <= mx.x && p.y >= mn.y && p.y <= mx.y &&
			    p.z + 36.0f >= mn.z && p.z - 36.0f <= mx.z)
				return true;
			pent = FIND_ENTITY_BY_CLASSNAME(pent, kClasses[i]);
		}
	}
	return false;
}

// Find a free standing position at (want.x, want.y): hull trace down from refZ + 72 to refZ - zrange,
// then check the hull fits (players included), no lava/slime and no hazard trigger.
static bool StandableAt(const Vector &want, float refZ, float zrange, Vector &out)
{
	TraceResult tr;
	UTIL_TraceHull(Vector(want.x, want.y, refZ + 72.0f), Vector(want.x, want.y, refZ - zrange),
	               ignore_monsters, human_hull, NULL, &tr);
	if (tr.fStartSolid || tr.fAllSolid || tr.flFraction >= 1.0f)
		return false;

	out = tr.vecEndPos;
	out.z += 1.0f;

	UTIL_TraceHull(out, out, dont_ignore_monsters, human_hull, NULL, &tr);
	if (tr.fStartSolid || tr.fAllSolid)
		return false;

	const int c = POINT_CONTENTS(out);
	if (c == CONTENTS_LAVA || c == CONTENTS_SLIME)
		return false;
	return !InHazardTrigger(out);
}

// Validate a wanted spawn position (duel mode). The client only SUGGESTS x/y; the server decides z.
static bool CheckSpot(Duel &d, int idx, const Vector &want, Vector &out, const char **why)
{
	CBasePlayer *pe = PlayerByIdx(OtherOf(&d, idx));
	if (!pe) { *why = "No opponent"; return false; }

	const Vector eo = pe->pev->origin;
	const float dx = want.x - eo.x;
	const float dy = want.y - eo.y;
	const float dist = (float)sqrt(dx * dx + dy * dy);

	if (dist < Opt(d, "ss_1v1_respawn_min")) { *why = "Too close to the enemy"; return false; }
	if (dist > Opt(d, "ss_1v1_respawn_max")) { *why = "Too far from the enemy";  return false; }

	if (!StandableAt(want, eo.z, Opt(d, "ss_1v1_respawn_zrange"), out))
	{
		*why = "Can't respawn there";
		return false;
	}

	if (Opt(d, "ss_1v1_los") == 0.0f)
	{
		TraceResult tr;
		UTIL_TraceLine(eo + pe->pev->view_ofs, out + Vector(0, 0, 17), ignore_monsters, pe->edict(), &tr);
		if (tr.flFraction >= 1.0f) { *why = "Pick a spot out of the enemy's sight"; return false; }
	}
	return true;
}

// Nearest safe standing spot around pos (used by the hide & seek auto respawn at the death location).
static bool SafeSpotNear(const Vector &pos, Vector &out)
{
	if (StandableAt(pos, pos.z, 96.0f, out))
		return true;
	static const float kR[] = { 48.0f, 96.0f, 160.0f, 256.0f };
	for (int r = 0; r < 4; r++)
	{
		for (int i = 0; i < 8; i++)
		{
			const float a = i * 0.7853982f;
			const Vector w(pos.x + (float)cos(a) * kR[r], pos.y + (float)sin(a) * kR[r], pos.z);
			if (StandableAt(w, pos.z, 96.0f, out))
				return true;
		}
	}
	return false;
}

// Random valid spot in the ring (used on pick timeout). Falls back to a map spawn.
static void AutoPick(Duel &d, CBasePlayer *p)
{
	const int idx = ENTINDEX(p->edict());
	CBasePlayer *pe = PlayerByIdx(OtherOf(&d, idx));
	if (pe)
	{
		const float minR = Opt(d, "ss_1v1_respawn_min");
		const float maxR = Opt(d, "ss_1v1_respawn_max");
		for (int i = 0; i < 64; i++)
		{
			const float a = RANDOM_FLOAT(0.0f, 6.2831853f);
			const float r = RANDOM_FLOAT(minR, maxR);
			const Vector want(pe->pev->origin.x + (float)cos(a) * r,
			                  pe->pev->origin.y + (float)sin(a) * r,
			                  pe->pev->origin.z);
			Vector out;
			const char *why = "";
			if (CheckSpot(d, idx, want, out, &why))
			{
				DoRespawn(d, p, &out);
				BeginGod(d, p);
				return;
			}
		}
	}
	DoRespawn(d, p, NULL);
	BeginGod(d, p);
}

// Hide & seek: automatic respawn at (or next to) the place where the player died.
static void HnsRespawn(Duel &d, CBasePlayer *p)
{
	const int idx = ENTINDEX(p->edict());
	Vector out;
	if (SafeSpotNear(g_deathPos[idx], out))
		DoRespawn(d, p, &out);
	else
		DoRespawn(d, p, NULL);
	BeginGod(d, p);
}

// ------------------------------------------------------------ match flow ---
// Cancel the duel completely (ghost mode off, nobody is a duelist any more).
// killPlayers: kill both duelists so they restart clean (used when a running match is aborted).
static void EndDuel(Duel &d, bool killPlayers)
{
	const int ids[2] = { d.duelist[0], d.duelist[1] };

	d.used = false; // first: from here on the duel does not exist, so ghost mode is off and the death hook ignores the kills below
	d.state = DUEL_OFF;
	d.duelist[0] = d.duelist[1] = 0;
	d.owner = 0;
	for (int k = 0; k < 2; k++)
	{
		if (ids[k] >= 1 && ids[k] <= 32)
			g_arena[ids[k]] = 0;
		ClearPlayerData(ids[k]);
	}
	RecountGhost();

	for (int k = 0; k < 2; k++)
	{
		CBasePlayer *p = PlayerByIdx(ids[k]);
		if (!p) continue;
		ClearGhostState(p);
		p->EnableControl(TRUE);
		if (killPlayers)
			KillPlayer(p);
	}
}

// A wave run became active: every duel is cancelled (ghost off, nobody killed) and the players are forced back into the game.
void Duel1v1_CancelAllForWave(void)
{
	for (int i = 0; i < MAX_DUELS; i++)
	{
		Duel &d = g_duels[i];
		if (!d.used) continue;
		const int ids[2] = { d.duelist[0], d.duelist[1] };
		EndDuel(d, false); // ghost mode, godmode, glow, NOTARGET off, controls back
		for (int k = 0; k < 2; k++)
		{
			CBasePlayer *p = PlayerByIdx(ids[k]);
			if (!p) continue;
			ClientPrint(p->pev, HUD_PRINTTALK, "[1v1] Duel cancelled: wavemode is active\n");
			if (!p->IsAlive())
				respawn(p->pev, FALSE); // forced back into the game; the wave code takes over from here
		}
	}
}

// Normal end of a match: ghost mode off, BOTH PLAYERS KILLED to fully reset them, back to the lobby for a rematch.
static void FinishToLobby(Duel &d)
{
	const int ids[2] = { d.duelist[0], d.duelist[1] };

	d.state = DUEL_WAITING; // ghost mode off from here on
	d.winner = 0;
	d.hider = 0;
	for (int k = 0; k < 2; k++)
		ClearPlayerData(ids[k]);
	d.cfgDirty = true;
	RecountGhost();

	for (int k = 0; k < 2; k++)
	{
		CBasePlayer *p = PlayerByIdx(ids[k]);
		if (!p) continue;
		ClearGhostState(p);
		p->EnableControl(TRUE);
		KillPlayer(p);
	}
}

static void LoadPresetInto(Duel &d, const char *name);

static bool StartLobby(int owner, int target)
{
	Duel *d = NULL;
	int slot = -1;
	for (int i = 0; i < MAX_DUELS; i++)
	{
		if (!g_duels[i].used) { d = &g_duels[i]; slot = i; break; }
	}
	if (!d)
		return false;

	memset(d, 0, sizeof(*d));
	d->used = true;
	d->state = DUEL_WAITING;
	d->duelist[0] = owner;
	d->duelist[1] = target;
	d->owner = owner;
	// this duel's settings start as a copy of the server defaults (the ss_1v1_* cvars)
	for (int i = 0; i < DUEL_NUM_OPTS; i++)
		d->opt[i] = CF(g_Duel1v1Opts[i].cvar);
	strncpy(d->weapons, CVAR_GET_STRING("ss_1v1_weapons"), sizeof(d->weapons) - 1);
	strncpy(d->hiderWeapons, CVAR_GET_STRING("ss_1v1_hns_hider_weapons"), sizeof(d->hiderWeapons) - 1);
	d->cfgDirty = true;

	g_arena[owner] = slot + 1;
	g_arena[target] = slot + 1;
	ClearPlayerData(owner);
	ClearPlayerData(target);

	CBasePlayer *po = PlayerByIdx(owner);
	CBasePlayer *pt = PlayerByIdx(target);
	if (po && pt)
	{
		ClientPrint(pt->pev, HUD_PRINTCENTER, UTIL_VarArgs("%s challenged you to a 1v1", STRING(po->pev->netname)));
		ClientPrint(pt->pev, HUD_PRINTTALK, UTIL_VarArgs("[1v1] %s challenged you. Ready up in the menu, or cancel it.\n", STRING(po->pev->netname)));
		ClientPrint(po->pev, HUD_PRINTTALK, UTIL_VarArgs("[1v1] You challenged %s. You choose the options, then both ready up.\n", STRING(pt->pev->netname)));
	}
	g_ghostDirty = true; // the "busy" flags changed
	return true;
}

static void StartCountdown(Duel &d)
{
	d.state = DUEL_COUNTDOWN; // ghost mode starts now
	RecountGhost();
	d.winner = 0;
	d.stateEnd = gpGlobals->time + Opt(d, "ss_1v1_countdown");

	if (Hns(d))
		d.hider = RANDOM_LONG(0, 1) ? d.duelist[0] : d.duelist[1];

	for (int k = 0; k < 2; k++)
	{
		const int idx = d.duelist[k];
		g_score[idx] = 0;
		g_ready[idx] = false;
		g_respawnAt[idx] = 0;
		g_hnsTime[idx] = Opt(d, "ss_1v1_hns_time");
		CBasePlayer *p = PlayerByIdx(idx);
		if (!p) continue;
		DoRespawn(d, p, NULL);
		p->EnableControl(FALSE);
	}
}

#define DUEL_RANKED_MIN_SECONDS 30

// ranked = official server, default settings and two different verified players
static void CaptureRanked(Duel &d)
{
	d.ranked = SSResults_Enabled();
	for (int i = 0; i < DUEL_NUM_OPTS; i++)
		if (d.opt[i] != CVAR_GET_FLOAT(g_Duel1v1Opts[i].cvar))
			d.ranked = false;
	if (strcmp(d.weapons, CVAR_GET_STRING("ss_1v1_weapons")) || strcmp(d.hiderWeapons, CVAR_GET_STRING("ss_1v1_hns_hider_weapons")))
		d.ranked = false;

	for (int k = 0; k < 2; k++)
	{
		CBasePlayer *p = PlayerByIdx(d.duelist[k]);
		if (!SSResults_PlayerID(p, d.ssId[k], sizeof(d.ssId[k])))
		{
			d.ranked = false;
			continue;
		}
		strncpy(d.ssName[k], STRING(p->pev->netname), sizeof(d.ssName[k]) - 1);
		d.ssName[k][sizeof(d.ssName[k]) - 1] = 0;
	}
	if (!strcmp(d.ssId[0], d.ssId[1]))
		d.ranked = false;

	for (int k = 0; k < 2; k++)
	{
		CBasePlayer *p = PlayerByIdx(d.duelist[k]);
		if (p)
			ClientPrint(p->pev, HUD_PRINTTALK, d.ranked ? "[1v1] This duel is RANKED\n" : "[1v1] This duel is unranked\n");
	}
}

// winner: 0 or 1 (index in duelist[]). Saved once per match.
static void SaveRanked(Duel &d, int winner, bool forfeit)
{
	const int secs = (int)(gpGlobals->time - d.matchStart);
	if (!d.ranked || !SSResults_Enabled())
		return;
	d.ranked = false;
	if (!forfeit && secs < DUEL_RANKED_MIN_SECONDS)
		return;

	char body[1024] = "";
	SSResults_Add(body, sizeof(body), "\"mode\":\"%s\",\"duration\":%d,\"forfeit\":%s",
		Hns(d) ? "ranked_hns" : "ranked_1v1", secs, forfeit ? "true" : "false");
	for (int n = 0; n < 2; n++)
	{
		const int k = n ? 1 - winner : winner;
		SSResults_Add(body, sizeof(body), ",\"%s\":{\"player_id\":\"%s\",\"name\":", n ? "loser" : "winner", d.ssId[k]);
		SSResults_String(body, sizeof(body), d.ssName[k]);
		SSResults_Add(body, sizeof(body), ",\"score\":%d}", g_score[d.duelist[k]]);
	}
	SSResults_Write("duel", body);
}

static void StartLive(Duel &d)
{
	d.state = DUEL_LIVE;
	d.matchStart = gpGlobals->time;
	CaptureRanked(d);
	for (int k = 0; k < 2; k++)
	{
		const int idx = d.duelist[k];
		CBasePlayer *p = PlayerByIdx(idx);
		if (!p) continue;
		p->EnableControl(TRUE);
		EnforceWeapons(d, p);
		BeginGod(d, p);
		if (Hns(d))
			ClientPrint(p->pev, HUD_PRINTCENTER, idx == d.hider ? "You are the HIDER - survive!" : "You are the SEEKER - find and kill the hider");
	}
}

// forcedWinner > 0: that edict index wins (hide & seek clock reached 0). Otherwise decided by score / clocks.
static void EndMatch(Duel &d, int forcedWinner)
{
	const int a = d.duelist[0], b = d.duelist[1];

	if (forcedWinner > 0)
		d.winner = forcedWinner;
	else if (Hns(d))
		d.winner = g_hnsTime[a] < g_hnsTime[b] ? a : (g_hnsTime[b] < g_hnsTime[a] ? b : 0);
	else
		d.winner = g_score[a] > g_score[b] ? a : (g_score[b] > g_score[a] ? b : 0);

	if (d.winner > 0)
		SaveRanked(d, d.winner == a ? 0 : 1, false);
	d.ranked = false;

	d.state = DUEL_ENDED;
	d.stateEnd = gpGlobals->time + 8.0f;
	g_choosing[a] = g_choosing[b] = false;
	g_respawnAt[a] = g_respawnAt[b] = 0;

	// the result is only sent to the two duelists
	CBasePlayer *pw = PlayerByIdx(d.winner);
	for (int k = 0; k < 2; k++)
	{
		CBasePlayer *p = PlayerByIdx(d.duelist[k]);
		if (!p) continue;
		if (!pw)
			ClientPrint(p->pev, HUD_PRINTTALK, "[1v1] Draw\n");
		else if (Hns(d))
			ClientPrint(p->pev, HUD_PRINTTALK, UTIL_VarArgs("[1v1] %s wins - the hider clock ran out\n", STRING(pw->pev->netname)));
		else
			ClientPrint(p->pev, HUD_PRINTTALK, UTIL_VarArgs("[1v1] %s wins %d - %d\n", STRING(pw->pev->netname), g_score[d.winner], g_score[OtherOf(&d, d.winner)]));
	}
}

void Duel1v1_PlayerKilled(CBasePlayer *victim, entvars_t *pevAttacker)
{
	if (!victim || !Duel1v1_Active())
		return;
	const int v = ENTINDEX(victim->edict());
	Duel *d = DuelOf(v);
	if (!d || d->state != DUEL_LIVE)
		return;
	const int e = OtherOf(d, v);

	g_godUntil[v] = 0;
	g_camValid[v] = false;

	if (Hns(*d))
	{
		// Auto respawn where the player died, after the cooldown. No spot picking in this mode.
		g_deathPos[v]  = victim->pev->origin;
		g_respawnAt[v] = gpGlobals->time + Opt(*d, "ss_1v1_hns_respawn");
		if (g_respawnAt[v] <= gpGlobals->time)
			g_respawnAt[v] = gpGlobals->time + 0.05f;

		// Only a kill by the other player counts: the seeker killing the hider swaps the roles.
		CBaseEntity *pAtt = pevAttacker ? CBaseEntity::Instance(pevAttacker) : NULL;
		const bool byEnemy = pAtt && pAtt->IsPlayer() && ENTINDEX(pAtt->edict()) == e;
		if (v == d->hider && byEnemy)
		{
			d->hider = e;
			g_applyRole[e] = true; // strip the new hider's knife next frame (not inside the damage call stack)
			CBasePlayer *pk = PlayerByIdx(e);
			if (pk) ClientPrint(pk->pev, HUD_PRINTCENTER, "You are now the HIDER");
			ClientPrint(victim->pev, HUD_PRINTCENTER, "You are now the SEEKER");
		}
		return;
	}

	// Duel: the opponent scores on any death (kill, suicide, world). If you want suicides to
	// cost a point instead, change it here using pevAttacker.
	if (e > 0 && g_score[e] < 255)
		g_score[e]++;

	g_choosing[v]  = true;
	g_pickStart[v] = gpGlobals->time;
}

// --------------------------------------------------------------- presets ---
// Parses 1v1_<name>.cfg itself and applies it to THIS duel only (an "exec" would change the server-wide defaults).
// Understood lines: "<cvar> <value>" or "<cvar> "<value>"" for the table rows, ss_1v1_weapons, ss_1v1_hns_hider_weapons.
static void LoadPresetInto(Duel &d, const char *name)
{
	char path[64];
	snprintf(path, sizeof(path), "1v1_%s.cfg", name);
	int len = 0;
	char *buf = (char *)LOAD_FILE_FOR_ME(path, &len);
	if (!buf)
	{
		ALERT(at_console, "[1v1] preset file %s not found\n", path);
		return;
	}

	const char *p = buf;
	const char *end = buf + len;
	while (p < end)
	{
		const char *ls = p;
		while (p < end && *p != '\n') p++;
		int ll = (int)(p - ls);
		if (p < end) p++;

		char line[256];
		if (ll > (int)sizeof(line) - 1) ll = (int)sizeof(line) - 1;
		memcpy(line, ls, ll);
		line[ll] = 0;

		char *s = line;
		while (*s == ' ' || *s == '\t') s++;
		if (!*s || (s[0] == '/' && s[1] == '/') || *s == '\r')
			continue;

		char *key = s;
		while (*s && *s != ' ' && *s != '\t') s++;
		if (*s) *s++ = 0;
		while (*s == ' ' || *s == '\t') s++;
		char *val = s;
		if (*val == '"')
		{
			val++;
			char *q = strchr(val, '"');
			if (q) *q = 0;
		}
		else
		{
			char *q = val;
			while (*q && *q != ' ' && *q != '\t' && *q != '\r') q++;
			*q = 0;
		}

		if (!strcmp(key, "ss_1v1_weapons"))
		{
			strncpy(d.weapons, val, sizeof(d.weapons) - 1);
			d.weapons[sizeof(d.weapons) - 1] = 0;
		}
		else if (!strcmp(key, "ss_1v1_hns_hider_weapons"))
		{
			strncpy(d.hiderWeapons, val, sizeof(d.hiderWeapons) - 1);
			d.hiderWeapons[sizeof(d.hiderWeapons) - 1] = 0;
		}
		else
		{
			const int i = OptIdx(key);
			if (i >= 0)
			{
				const Duel1v1Opt &o = g_Duel1v1Opts[i];
				float v = (float)atof(val);
				if (v < o.minv) v = o.minv;
				if (v > o.maxv) v = o.maxv;
				if (o.type == DOPT_BOOL) v = (v != 0.0f) ? 1.0f : 0.0f;
				if (o.type == DOPT_INT)  v = (float)floor(v + 0.5f);
				d.opt[i] = v;
			}
		}
	}
	FREE_FILE(buf);
	FixRespawnBounds(d);
	d.cfgDirty = true;
}

// ------------------------------------------------------------- messaging ---
void Duel1v1_LinkUserMessages(void)
{
	gmsgDuelState = REG_USER_MSG("DuelState", -1);
	gmsgDuelCfg   = REG_USER_MSG("DuelCfg", -1);
	gmsgDuelSound = REG_USER_MSG("DuelSound", -1);
	gmsgDuelGhost = REG_USER_MSG("DuelGhost", -1);
}

// Settings of a duel go only to its two players.
static void SendCfg(Duel &d)
{
	if (!gmsgDuelCfg) return;
	int mask = 0;
	for (int i = 0; i < DUEL_NUM_WEAPONS; i++)
		if (ListHasIn(d.weapons, g_Duel1v1Weapons[i].classname))
			mask |= (1 << i);

	for (int k = 0; k < 2; k++)
	{
		CBasePlayer *p = PlayerByIdx(d.duelist[k]);
		if (!p) continue;
		MESSAGE_BEGIN(MSG_ONE, gmsgDuelCfg, NULL, p->pev);
			WRITE_BYTE(DUEL_NUM_OPTS);
			for (int i = 0; i < DUEL_NUM_OPTS; i++)
				WRITE_LONG((int)(d.opt[i] * 1000.0f));
			WRITE_LONG(mask);
		MESSAGE_END();
	}
}

// Who is in which world (for the client side event filter) and who is busy (for the challenge list).
// One byte per player index 1..32: bit 7 = in a duel (lobby or match), low bits = ghost arena (0 = outside).
static void SendGhost(void)
{
	if (!gmsgDuelGhost) return;
	MESSAGE_BEGIN(MSG_BROADCAST, gmsgDuelGhost);
		for (int i = 1; i <= 32; i++)
		{
			const Duel *d = DuelOf(i);
			int b = 0;
			if (d)
			{
				b |= 0x80;
				if (GhostOn(d))
					b |= (g_arena[i] & 0x7F);
			}
			WRITE_BYTE(b);
		}
	MESSAGE_END();
}

// Players who are not in a duel receive state OFF: they must not see scores, clocks or results.
static void SendState(CBasePlayer *p, float now)
{
	const int idx = ENTINDEX(p->edict());
	const Duel *d = DuelOf(idx);
	const bool duelist = d != NULL;
	const int  e = duelist ? OtherOf(d, idx) : 0;
	CBasePlayer *pe = PlayerByIdx(e);
	const bool hns = duelist && Hns(*d);
	const int stateOut = duelist ? d->state : DUEL_OFF;

	int secLeft = -1;
	if (duelist && d->state == DUEL_COUNTDOWN)
	{
		secLeft = (int)ceil(d->stateEnd - now);
		if (secLeft < 0) secLeft = 0;
	}
	else if (duelist && d->state == DUEL_LIVE && Opt(*d, "ss_1v1_timelimit") > 0)
	{
		secLeft = (int)ceil(d->matchStart + Opt(*d, "ss_1v1_timelimit") * 60.0f - now);
		if (secLeft < 0) secLeft = 0;
	}

	int flags = 0;
	if (duelist)
	{
		if (g_ready[idx])               flags |= 1;
		if (e && g_ready[e])            flags |= 2;
		if (g_choosing[idx])            flags |= 4;   // duel mode only: client switches to the top-down camera
		flags |= 8;
	}

	int pickTenths = 0;
	if (duelist && g_choosing[idx])
	{
		pickTenths = (int)((Opt(*d, "ss_1v1_pick_timeout") - (now - g_pickStart[idx])) * 10.0f);
		if (pickTenths < 0) pickTenths = 0;
	}

	// 0 = none, 1 = you won, 2 = enemy won, 3 = draw
	int winnerRel = 0;
	if (duelist && d->state == DUEL_ENDED)
		winnerRel = (d->winner == 0) ? 3 : (d->winner == idx ? 1 : 2);

	// hide & seek extras
	int hiderRel = 0, myT = 0, enT = 0, respTenths = 0;
	if (hns)
	{
		hiderRel = (d->hider == idx) ? 1 : 2;
		myT = (int)(g_hnsTime[idx] * 10.0f);
		enT = e ? (int)(g_hnsTime[e] * 10.0f) : 0;
		if (g_respawnAt[idx] > 0.0f)
		{
			respTenths = (int)((g_respawnAt[idx] - now) * 10.0f);
			if (respTenths < 0) respTenths = 0;
		}
	}

	// 0 = not in a duel, 1 = you started the duel, 2 = the enemy started it
	int ownerRel = 0;
	if (duelist)
		ownerRel = (d->owner == idx) ? 1 : 2;

	Vector eo = pe ? pe->pev->origin : Vector(0, 0, 0);

	MESSAGE_BEGIN(MSG_ONE_UNRELIABLE, gmsgDuelState, NULL, p->pev);
		WRITE_BYTE(stateOut);
		WRITE_BYTE(duelist ? g_score[idx] : 0);
		WRITE_BYTE(duelist && e ? g_score[e] : 0);
		WRITE_BYTE(duelist ? (int)Opt(*d, "ss_1v1_killlimit") : 0);
		WRITE_SHORT(secLeft);
		WRITE_BYTE(flags);
		WRITE_BYTE(e);
		WRITE_BYTE(winnerRel);
		WRITE_SHORT(pickTenths);
		WRITE_LONG((int)(eo.x * 10.0f));
		WRITE_LONG((int)(eo.y * 10.0f));
		WRITE_LONG((int)(eo.z * 10.0f));
		WRITE_BYTE(hns ? 1 : 0);
		WRITE_BYTE(hiderRel);
		WRITE_SHORT(myT);
		WRITE_SHORT(enT);
		WRITE_SHORT(respTenths);
		WRITE_BYTE(ownerRel);
	MESSAGE_END();
}

// ----------------------------------------------------------------- think ---
void Duel1v1_Init(void)
{
	for (int i = 0; i < DUEL_NUM_OPTS; i++)
	{
		if (CVAR_GET_POINTER(g_Duel1v1Opts[i].cvar))
			continue; // already exists (your own mechanic cvars), do not re-register
		g_cvars[i].name   = (char *)g_Duel1v1Opts[i].cvar;
		g_cvars[i].string = (char *)g_Duel1v1Opts[i].defval;
		g_cvars[i].flags  = FCVAR_SERVER;
		g_cvars[i].value  = 0;
		g_cvars[i].next   = NULL;
		CVAR_REGISTER(&g_cvars[i]);
	}
	CVAR_REGISTER(&g_cvEnable);
	CVAR_REGISTER(&g_cvWeapons);
	CVAR_REGISTER(&g_cvHiderWeapons);
	CVAR_REGISTER(&g_cvSound);
	CVAR_REGISTER(&g_cvDebug);

	memset(g_duels, 0, sizeof(g_duels));
	memset(g_arena, 0, sizeof(g_arena));
	memset(g_scActive, 0, sizeof(g_scActive));
	for (int i = 0; i < 33; i++)
		ClearPlayerData(i);

	// Sound isolation: all sounds the game DLL emits go through g_engfuncs.pfnEmitSound.
	if (!g_origEmitSound && g_engfuncs.pfnEmitSound != Duel_EmitSound)
	{
		g_origEmitSound = g_engfuncs.pfnEmitSound;
		g_engfuncs.pfnEmitSound = Duel_EmitSound;
	}
}

static void ThinkDuel(Duel &d, float now, float dt)
{
	// someone left: end it, kill the one who stayed so he restarts clean
	if (!PlayerByIdx(d.duelist[0]) || !PlayerByIdx(d.duelist[1]))
	{
		// leaving a live ranked match counts as a loss
		if (d.state == DUEL_LIVE && (PlayerByIdx(d.duelist[0]) || PlayerByIdx(d.duelist[1])))
			SaveRanked(d, PlayerByIdx(d.duelist[0]) ? 0 : 1, true);
		EndDuel(d, true);
		return;
	}

	switch (d.state)
	{
	case DUEL_WAITING:
		for (int k = 0; k < 2; k++)
		{
			CBasePlayer *p = PlayerByIdx(d.duelist[k]);
			if (p) LobbyProtect(p);
		}
		if (g_ready[d.duelist[0]] && g_ready[d.duelist[1]])
			StartCountdown(d);
		break;

	case DUEL_COUNTDOWN:
		if (now >= d.stateEnd)
			StartLive(d);
		break;

	case DUEL_LIVE:
	{
		const int a = d.duelist[0], b = d.duelist[1];
		const float tl = Opt(d, "ss_1v1_timelimit");

		if (Hns(d))
		{
			// Only the hider's clock ticks, and only while the hider is alive.
			CBasePlayer *h = PlayerByIdx(d.hider);
			if (h && h->IsAlive())
			{
				g_hnsTime[d.hider] -= dt;
				if (g_hnsTime[d.hider] <= 0.0f)
				{
					g_hnsTime[d.hider] = 0.0f;
					EndMatch(d, d.hider);
					break;
				}
			}

			// automatic respawns at the death location
			for (int k = 0; k < 2; k++)
			{
				const int idx = d.duelist[k];
				CBasePlayer *p = PlayerByIdx(idx);
				if (p && g_respawnAt[idx] > 0.0f && now >= g_respawnAt[idx])
					HnsRespawn(d, p);
			}
		}
		else
		{
			const int kl = (int)Opt(d, "ss_1v1_killlimit");
			if (g_score[a] >= kl || g_score[b] >= kl)
			{
				EndMatch(d, 0);
				break;
			}

			for (int k = 0; k < 2; k++)
			{
				const int idx = d.duelist[k];
				CBasePlayer *p = PlayerByIdx(idx);
				if (!p) continue;
				if (g_choosing[idx] && now - g_pickStart[idx] >= Opt(d, "ss_1v1_pick_timeout"))
					AutoPick(d, p);
			}
		}

		if (tl > 0 && now >= d.matchStart + tl * 60.0f)
			EndMatch(d, 0);
		break;
	}

	case DUEL_ENDED:
		if (now >= d.stateEnd)
			FinishToLobby(d); // kills both players, ghost mode off, back to the lobby
		break;
	}

	if (!d.used)
		return;

	// role swap: apply the new loadout (new hider loses the melee weapon and selects the camera)
	if (d.state == DUEL_LIVE)
	{
		for (int k = 0; k < 2; k++)
		{
			const int idx = d.duelist[k];
			CBasePlayer *p = PlayerByIdx(idx);
			if (p && g_applyRole[idx])
			{
				g_applyRole[idx] = false;
				EnforceWeapons(d, p);
			}
		}
	}

	// godmode expiry / end on fire, keep FL_NOTARGET on (other code may clear the flags)
	if (GhostOn(&d))
	{
		for (int k = 0; k < 2; k++)
		{
			const int idx = d.duelist[k];
			CBasePlayer *p = PlayerByIdx(idx);
			if (!p) continue;
			p->pev->flags |= FL_NOTARGET;
			if (g_godUntil[idx] <= 0) continue;
			const bool fired = Opt(d, "ss_1v1_god_endonfire") != 0.0f && (p->pev->button & (IN_ATTACK | IN_ATTACK2));
			if (now >= g_godUntil[idx] || fired)
				EndGod(p);
		}
	}

	if (d.cfgDirty || now >= d.nextCfg)
	{
		SendCfg(d);
		d.cfgDirty = false;
		d.nextCfg = now + 2.0f;
	}
}

void Duel1v1_Think(void)
{
	Duel1v1_SemiclipEnd();
	const float now = gpGlobals->time;

	if (!Duel1v1_Active())
	{
		for (int i = 0; i < MAX_DUELS; i++)
			if (g_duels[i].used)
				EndDuel(g_duels[i], true);
		return;
	}

	// Safety net: a wave run became active while duels existed -> cancel them before anything else.
	if (Wave_DuelPhase() == 2)
	{
		for (int i = 0; i < MAX_DUELS; i++)
		{
			if (g_duels[i].used)
			{
				Duel1v1_CancelAllForWave();
				break;
			}
		}
	}

	// Safety net: stop duels before the engine runs out of edicts.
	const int ents = NUMBER_OF_ENTITIES();
	if (ents > gpGlobals->maxEntities - 100)
	{
		ALERT(at_console, "[1v1] entity count critical (%d), disabling duels (ss_1v1 0)\n", ents);
		CVAR_SET_FLOAT("ss_1v1", 0);
		return;
	}

	float dt = now - g_lastThink;
	g_lastThink = now;
	if (dt < 0.0f) dt = 0.0f;
	if (dt > 0.25f) dt = 0.25f;

	bool anyUsed = false, anyChoosing = false;
	for (int i = 0; i < MAX_DUELS; i++)
	{
		Duel &d = g_duels[i];
		if (!d.used) continue;
		ThinkDuel(d, now, dt);
		if (!d.used) continue;
		anyUsed = true;
		if (g_choosing[d.duelist[0]] || g_choosing[d.duelist[1]])
			anyChoosing = true;
	}
	RecountGhost();

	if (g_cvDebug.value > 0)
	{
		static float s_nextLog = 0;
		if (anyUsed && now >= s_nextLog)
		{
			s_nextLog = now + 0.5f;
			ALERT(at_console, "[1v1] duels running, ghost arenas %d, entities %d/%d\n", g_nGhost, ents, gpGlobals->maxEntities);
		}
	}

	// groups / busy flags to everybody
	if (g_ghostDirty || now >= g_nextGhost)
	{
		SendGhost();
		g_ghostDirty = false;
		g_nextGhost = now + 0.5f;
	}

	// state to every client (fast while someone is choosing so the ring follows the enemy)
	if (now >= g_nextState)
	{
		g_nextState = now + (!anyUsed ? 0.5f : (anyChoosing ? 0.05f : 0.1f));
		for (int i = 1; i <= gpGlobals->maxClients && i <= 32; i++)
		{
			CBasePlayer *p = PlayerByIdx(i);
			if (p && !(p->pev->flags & FL_FAKECLIENT)) SendState(p, now);
		}
	}
}

// --------------------------------------------------------- client commands ---
bool Duel1v1_ClientCommand(CBasePlayer *p, const char *cmd)
{
	if (strncmp(cmd, "1v1_", 4) != 0)
		return false;

	const int idx  = ENTINDEX(p->edict());
	const int argc = CMD_ARGC();
	const float now = gpGlobals->time;

	if (!Duel1v1_Active())
	{
		ClientPrint(p->pev, HUD_PRINTTALK, "[1v1] Duels are disabled on this server\n");
		return true;
	}

	Duel *d = DuelOf(idx);
	const bool owner = d && idx == d->owner;
	// options can be changed by the duel owner, in the lobby only
	const bool canEdit = owner && d->state == DUEL_WAITING;

	if (!strcmp(cmd, "1v1_challenge"))
	{
		if (Wave_DuelPhase() == 2)
		{
			ClientPrint(p->pev, HUD_PRINTTALK, "[1v1] Duels are disabled while wavemode is active\n");
			return true;
		}
		if (argc < 2) return true;
		if (d)
		{
			ClientPrint(p->pev, HUD_PRINTTALK, "[1v1] You are already in a duel (cancel it first)\n");
			return true;
		}
		const int target = atoi(CMD_ARGV(1));
		CBasePlayer *pt = PlayerByIdx(target);
		if (!pt || target == idx) { ClientPrint(p->pev, HUD_PRINTTALK, "[1v1] Invalid opponent\n"); return true; }
		if (!IsHuman(p) || !IsHuman(pt)) { ClientPrint(p->pev, HUD_PRINTTALK, "[1v1] You can only duel a human player\n"); return true; }
		if (DuelOf(target)) { ClientPrint(p->pev, HUD_PRINTTALK, UTIL_VarArgs("[1v1] %s is already in a duel\n", STRING(pt->pev->netname))); return true; }
		if (!StartLobby(idx, target)) { ClientPrint(p->pev, HUD_PRINTTALK, "[1v1] Too many duels are running right now\n"); return true; }
		return true;
	}

	if (!d)
		return true; // everything below needs a duel

	if (!strcmp(cmd, "1v1_cancel"))
	{
		const int other = OtherOf(d, idx);
		const bool wasMatch = (d->state != DUEL_WAITING);
		CBasePlayer *po = PlayerByIdx(other);
		if (po)
			ClientPrint(po->pev, HUD_PRINTTALK, UTIL_VarArgs("[1v1] %s cancelled the duel\n", STRING(p->pev->netname)));
		// so does cancelling it
		if (d->state == DUEL_LIVE)
			SaveRanked(*d, idx == d->duelist[0] ? 1 : 0, true);
		EndDuel(*d, wasMatch); // a running match is aborted: both players are killed to reset them
		return true;
	}

	if (!strcmp(cmd, "1v1_ready"))
	{
		if (d->state != DUEL_WAITING)
			return true;
		g_ready[idx] = !g_ready[idx];
		return true;
	}

	if (!strcmp(cmd, "1v1_set"))
	{
		if (!canEdit)
		{
			ClientPrint(p->pev, HUD_PRINTTALK, owner ? "[1v1] Settings are locked during a match\n" : "[1v1] Only the player who started the duel can change the settings\n");
			return true;
		}
		if (argc < 3) return true;
		const int i = OptIdx(CMD_ARGV(1));
		if (i < 0) return true;
		const Duel1v1Opt &o = g_Duel1v1Opts[i];

		float v = (float)atof(CMD_ARGV(2));
		if (v < o.minv) v = o.minv;
		if (v > o.maxv) v = o.maxv;
		if (o.type == DOPT_BOOL) v = (v != 0.0f) ? 1.0f : 0.0f;
		if (o.type == DOPT_INT)  v = (float)floor(v + 0.5f);
		d->opt[i] = v;
		FixRespawnBounds(*d);
		d->cfgDirty = true;
		return true;
	}

	if (!strcmp(cmd, "1v1_weapon"))
	{
		if (!canEdit || argc < 3) return true;
		bool known = false;
		for (int i = 0; i < DUEL_NUM_WEAPONS; i++)
			if (!strcmp(g_Duel1v1Weapons[i].classname, CMD_ARGV(1))) known = true;
		if (!known) return true;
		SetWeaponAllowed(*d, CMD_ARGV(1), atoi(CMD_ARGV(2)) != 0);
		d->cfgDirty = true;
		return true;
	}

	if (!strcmp(cmd, "1v1_preset"))
	{
		if (!canEdit || argc < 2) return true;
		const char *name = CMD_ARGV(1);
		char safe[32];
		int n = 0;
		for (; name[n] && n < 31; n++)
		{
			const char c = name[n];
			if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'))
				return true;
			safe[n] = c;
		}
		safe[n] = 0;
		if (!n) return true;
		LoadPresetInto(*d, safe);
		return true;
	}

	if (!strcmp(cmd, "1v1_cam"))
	{
		if (argc < 4 || d->state != DUEL_LIVE || !g_choosing[idx]) return true;
		g_camOrg[idx]  = Vector((float)atof(CMD_ARGV(1)), (float)atof(CMD_ARGV(2)), (float)atof(CMD_ARGV(3)));
		g_camTime[idx] = now;
		g_camValid[idx] = true;
		return true;
	}

	if (!strcmp(cmd, "1v1_respawn"))
	{
		if (argc < 3 || d->state != DUEL_LIVE || !g_choosing[idx]) return true;
		const Vector want((float)atof(CMD_ARGV(1)), (float)atof(CMD_ARGV(2)), 0.0f);
		Vector out;
		const char *why = "";
		if (!CheckSpot(*d, idx, want, out, &why))
		{
			ClientPrint(p->pev, HUD_PRINTCENTER, why);
			return true;
		}
		DoRespawn(*d, p, &out);
		BeginGod(*d, p);
		return true;
	}

	return true; // unknown 1v1_ command, swallow it
}
