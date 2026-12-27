// ss_results.h - finished ranked results, written as JSON files for the website plugins
#ifndef SS_RESULTS_H
#define SS_RESULTS_H

class CBasePlayer;

#define SS_PLAYERID_LEN 40

void SSResults_Init(void); // registers ss_ranked

// ss_ranked 1 and sv_cheats 0
bool SSResults_Enabled(void);

// copies the engine-verified "SS_..." ID; false if this player is not verified
bool SSResults_PlayerID(CBasePlayer *pPlayer, char *out, int size);

// appends str to json as a quoted, escaped JSON string
void SSResults_String(char *json, int size, const char *str);

// appends printf-style text to json
void SSResults_Add(char *json, int size, const char *fmt, ...);

// writes the object "{"type":..,"id":..,"map":..,<body>}" to <gamedir>/ss_results/
void SSResults_Write(const char *type, const char *body);

#endif // SS_RESULTS_H
