#ifndef DUEL1V1_H
#define DUEL1V1_H

class CBasePlayer;
class CBaseEntity;
struct playermove_s;

// ---- lifecycle hooks (see GHOST_MODE.md for where each one goes) ----
void Duel1v1_Init(void);                 // GameDLLInit()
void Duel1v1_Precache(void);             // ClientPrecache()
void Duel1v1_LinkUserMessages(void);     // LinkUserMessages()
void Duel1v1_Think(void);                // StartFrame()

// ---- client commands: returns true if the command was a 1v1_* command ----
bool Duel1v1_ClientCommand(CBasePlayer *pPlayer, const char *pcmd);

// ---- queries / events ----
bool Duel1v1_Active(void);                                   // ss_1v1 != 0 (duels are allowed on this server)
bool Duel1v1_IsChoosing(CBasePlayer *pPlayer);               // dead and NOT allowed to respawn by itself (picking, or waiting for the auto respawn)
void Duel1v1_PlayerKilled(CBasePlayer *pVictim, entvars_t *pevAttacker);
bool Duel1v1_PlayerMayHave(CBasePlayer *pPlayer, const char *classname); // arena/role aware weapon check (GiveNamedItem / AddPlayerItem)
bool Duel1v1_WeaponAllowed(const char *classname);           // DEPRECATED, always true. Switch your hooks to Duel1v1_PlayerMayHave.
bool Duel1v1_GetPVSOrigin(edict_t *pClient, Vector &outOrigin); // SetupVisibility override

// ---- ghost mode ----
bool Duel1v1_HideEntity(edict_t *ent, edict_t *host);        // AddToFullPack: true = do not send ent to host
bool Duel1v1_ShouldCollide(edict_t *pentTouched, edict_t *pentOther); // ShouldCollide: false = pass through each other
bool Duel1v1_AllowDamage(CBaseEntity *pVictim, entvars_t *pevInflictor, entvars_t *pevAttacker); // CBasePlayer::TakeDamage / CBaseMonster::TakeDamage
bool Duel1v1_Separated(edict_t *a, edict_t *b);              // true if a and b are in different worlds (use it in bot/AI target selection)

// ---- sound isolation (v4) ----
// Call from PM_Move on the server (pm_shared.c is C, hence extern "C"): routes footsteps through the sound isolation.
#ifdef __cplusplus
extern "C" {
#endif
void Duel1v1_HookPM(struct playermove_s *ppmove);
#ifdef __cplusplus
}
#endif

// ---- v5 ----
void Duel1v1_SemiclipBegin(CBasePlayer *pMover);   // CBasePlayer::PreThink, first line
void Duel1v1_SemiclipEnd(void);                    // restores the solidity changed by Begin
class Duel1v1SemiclipScope                         // CBasePlayer::PostThink, first line: Duel1v1SemiclipScope scope;
{
public:
	~Duel1v1SemiclipScope() { Duel1v1_SemiclipEnd(); }
};
void Duel1v1_CancelAllForWave(void);               // call when a wave run becomes active, BEFORE the wave code spawns/teleports players

#endif // DUEL1V1_H
