# SourceSurge Linux Port Audit (Phase 1)

Repo: D:\.SourceSurge_gld\halflife-updated-master
Branch: master (clean at audit start, up to date with origin/master)
HEAD at audit: b3c2ef8 grenade parry + CS-style grenade throw modes

## Scope
Audited server/client build paths (dlls/, cl_dll/, game_shared/, public/, common/, CMake, linux/Makefile, VS2019 projects) for Linux x86_64 port. utils/ contains Windows-only tool code but is not part of requested game binaries.

## Key findings
- Build drift (HIGH): VS projects build mod files missing from CMake/linux makefiles.
  - Server missing from CMake/Makefile: checkpoint.cpp debug_bot.cpp duel1v1.cpp edgebug.cpp grapple.cpp health_on_kill.cpp hitfeedback.cpp jumpstats.cpp melee_kb.cpp movement_tech.cpp photo.cpp photocamera.cpp points.cpp slam.cpp sniper.cpp stats.cpp surffix.cpp wave.cpp
  - Client missing: bodycam.cpp hl_discord_rpc.cpp hud_duel1v1.cpp hud_edgebug.cpp hud_grapplecharge.cpp hud_hitfeedback.cpp hud_jumpstats.cpp hud_meleecharges.cpp hud_photo.cpp hud_points.cpp hud_scope.cpp hud_wavemode.cpp (and Makefile also missing hud_speedometer.cpp hud_timer.cpp)
  - Not in VS (do not add blindly): dlls/parry_additions.cpp dlls/playermonster.cpp dlls/Wxdebug.cpp cl_dll/GameStudioModelRenderer_Sample.cpp cl_dll/overview.cpp
- x86_64 blockers (HIGH): linux/Makefile hardcodes i386/-m32/pentium-m/387 and links bundled 32-bit vgui.so/libSDL2-2.0.so.0. cmake/LinuxToolchain.cmake forces i386/gcc-11/-m32. Root CMake applies -march=pentium-m -mfpmath=387 unconditionally for GCC/Clang. cl_dll CMake copies bundled 32-bit Linux libs.
- Discord RPC (HIGH): cl_dll/hl_discord_rpc.cpp + cdll_int.cpp + input.cpp wire Discord RPC unconditionally; repo had only Windows discord-rpc.lib. User requested downloading Linux discord-rpc libs from GitHub (v3.4.0) and using CMake.
- Portability (MED): game_shared/voice_status.cpp used unguarded _snprintf at lines ~213/~358 (fixed). hud_hitfeedback.cpp uses std::filesystem (C++17, ok but needs to be in build).
- Case sensitivity (MED): hitsound code uses sound/hitsounds/*.wav lowercase; weapon_sniper.txt exists in sourcesurge_gs sprites (lowercase) but not in source repo sprites/. Source repo lacks sound/models/materials assets; verify against actual sourcesurge_gs package.
- wave.cpp ss_dllinfo has Windows-only Win32 API declarations guarded by #ifdef _WIN32; Linux falls back safely.

## Phase 2 decisions (from user)
- Use CMake for Linux x86_64.
- Download Linux discord-rpc files from GitHub (done: discord/discord-rpc v3.4.0 linux dynamic/static x86_64 libs placed in lib/public/linux64/).
- Game assets located at D:\.SourceSurge_gld\xash3d-fwgs-win32-i386\valve and ...\sourcesurge_gs.
- No Linux test environment available now; user can set one up.

## Status
Phase 1 audit completed. Phase 2 in progress.
