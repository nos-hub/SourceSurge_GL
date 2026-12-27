// ss_results.cpp - outbox of ranked results. The game never talks to the website itself:
// it drops one .json file per result, a plugin/bridge process sends it and deletes it.
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <direct.h>
#define SS_MKDIR(p) _mkdir(p)
#else
#include <sys/stat.h>
#define SS_MKDIR(p) mkdir(p, 0755)
#endif

#include "extdll.h"
#include "util.h"
#include "cbase.h"
#include "player.h"
#include "ss_results.h"

static cvar_t g_cvRanked = { "ss_ranked", "0", FCVAR_SERVER }; // 1 on the official servers only

void SSResults_Init(void)
{
	CVAR_REGISTER(&g_cvRanked);
}

bool SSResults_Enabled(void)
{
	return g_cvRanked.value != 0 && CVAR_GET_FLOAT("sv_cheats") <= 0;
}

bool SSResults_PlayerID(CBasePlayer *pPlayer, char *out, int size)
{
	out[0] = 0;
	if (!pPlayer)
		return false;
	const char *id = GETPLAYERAUTHID(pPlayer->edict());
	if (!id || strncmp(id, "SS_", 3) != 0)
		return false;
	strncpy(out, id, size - 1);
	out[size - 1] = 0;
	return true;
}

void SSResults_Add(char *json, int size, const char *fmt, ...)
{
	const int len = (int)strlen(json);
	if (len >= size - 1)
		return;
	va_list args;
	va_start(args, fmt);
	vsnprintf(json + len, size - len, fmt, args);
	va_end(args);
}

void SSResults_String(char *json, int size, const char *str)
{
	SSResults_Add(json, size, "\"");
	for (const unsigned char *c = (const unsigned char *)str; *c; c++)
	{
		if (*c == '"' || *c == '\\')
			SSResults_Add(json, size, "\\%c", *c);
		else if (*c >= 32)
			SSResults_Add(json, size, "%c", *c);
	}
	SSResults_Add(json, size, "\"");
}

void SSResults_Write(const char *type, const char *body)
{
	char dir[512], tmp[640], path[640], gamedir[256], id[64];
	static int counter = 0;

	GET_GAME_DIR(gamedir);
	snprintf(dir, sizeof(dir), "%s/ss_results", gamedir);
	SS_MKDIR(dir);

	// unique id: the website uses it to ignore a result it already has
	snprintf(id, sizeof(id), "%ld-%08x-%d", (long)time(NULL), (unsigned)RANDOM_LONG(0, 0x7FFFFFFF), ++counter);
	snprintf(tmp, sizeof(tmp), "%s/%s_%s.tmp", dir, type, id);
	snprintf(path, sizeof(path), "%s/%s_%s.json", dir, type, id);

	FILE *f = fopen(tmp, "wb");
	if (!f)
	{
		ALERT(at_console, "[ss] cannot write %s, result lost\n", tmp);
		return;
	}

	char map[128] = "";
	SSResults_String(map, sizeof(map), STRING(gpGlobals->mapname));
	const bool ok = fprintf(f, "{\"type\":\"%s\",\"id\":\"%s\",\"map\":%s,%s}\n", type, id, map, body) > 0;

	// rename only once complete, so the sender never reads a half written file
	if (fclose(f) != 0 || !ok || rename(tmp, path) != 0)
		ALERT(at_console, "[ss] cannot save %s\n", path);
}
