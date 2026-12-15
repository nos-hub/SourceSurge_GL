// =====================================================================
// 1) weapons.h  (declarations)
// =====================================================================

// --- class CCrowbar: add ---
//	bool TryParry();

// --- class CHandGrenade: add ---
//	void SecondaryAttack() override;
//	void PrimeGrenade();
//	void UpdateThrowMode();
//	int m_iThrowMode;

// --- class CGrenade: add ---
//	bool m_bParried;
//	void EXPORT ParryTouch(CBaseEntity* pOther);
//	void Parry(CBaseEntity* pParrier, const Vector& vecDir);
//	void ParryInstant(CBaseEntity* pParrier, const Vector& vecPos, const Vector& vecNormal);

// =====================================================================
// 2) dlls/grenade.cpp  (add at the bottom, server only)
// =====================================================================

#define GRENADE_PARRY_SPEED 1500.0f
#define GRENADE_PARRY_MAX_LIFETIME 30.0f // safety net only, a parried nade should detonate on contact

// Light parry: straight shot toward the crosshair, no gravity, explodes only on world/player/NPC contact
void CGrenade::Parry(CBaseEntity* pParrier, const Vector& vecDir)
{
	m_bParried = true;

	// kills are credited to the parrier. Owner also means the nade won't collide with the parrier.
	pev->owner = pParrier->edict();

	pev->flags &= ~FL_ONGROUND;
	pev->groundentity = NULL;
	pev->movetype = MOVETYPE_FLY; // straight line, no gravity
	pev->velocity = vecDir * GRENADE_PARRY_SPEED;
	pev->angles = UTIL_VecToAngles(vecDir);

	// TumbleThink would detonate on fuse expiry; push it far away
	pev->dmgtime = gpGlobals->time + GRENADE_PARRY_MAX_LIFETIME;

	SetTouch(&CGrenade::ParryTouch);
}

void CGrenade::ParryTouch(CBaseEntity* pOther)
{
	// don't pop on other grenades
	if (FClassnameIs(pOther->pev, "grenade"))
		return;

	Detonate();
}

// Heavy parry: hitscan. Teleport to the crosshair hit point and explode on the next think.
void CGrenade::ParryInstant(CBaseEntity* pParrier, const Vector& vecPos, const Vector& vecNormal)
{
	m_bParried = true;
	pev->owner = pParrier->edict();

	SetTouch(NULL);
	pev->movetype = MOVETYPE_NONE;
	pev->velocity = g_vecZero;

	UTIL_SetOrigin(pev, vecPos + vecNormal * 4.0f);

	SetThink(&CGrenade::Detonate);
	pev->nextthink = gpGlobals->time;
}

// =====================================================================
// 3) Small extras
// =====================================================================
// - CGrenade::Spawn(): add  m_bParried = false;
// - If CGrenade has a TYPEDESCRIPTION m_SaveData, add
//     DEFINE_FIELD(CGrenade, m_bParried, FIELD_BOOLEAN),
//   so save/restore keeps it (otherwise it isn't needed for gameplay).
