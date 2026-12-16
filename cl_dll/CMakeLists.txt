# Begin special case stuff for dynamic libraries included with the game
# vgui and SDL2 are dynamic libraries that are load-time linked by the client
# For Windows this requires us to link with the import libraries
# For Linux this requires the .so files to be located next to the client
# so that the path embedded in the resulting client.so is a filename without any path component to it,
# so that when the library is loaded its path is resolved relative to the executable (hl_linux)
# The actual .so files are next to hl_linux so that's where the paths must point to.
# This is how it was done in the original Linux makefiles as well
# DO NOT DO THIS FOR ANY OTHER LIBRARIES YOU USE! If you must ship a dynamic library you should use the same approach used for OpenAL.

add_library(SDL2 SHARED IMPORTED)
target_include_directories(SDL2 INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/../external)

if (NOT USE_STATIC_FREEVGUI)
	add_library(vgui SHARED IMPORTED)
	target_include_directories(vgui INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/../utils/vgui/include)
else()
	# FreeVGUI provides the vgui target; keep using the original VGUI headers.
	target_include_directories(vgui INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/../utils/vgui/include)
endif()

if (WIN32)
	if (NOT USE_STATIC_FREEVGUI)
		set_target_properties(vgui PROPERTIES IMPORTED_IMPLIB "${CMAKE_CURRENT_SOURCE_DIR}/../utils/vgui/lib/win32_vc16/vgui.lib")
	endif()
	set_target_properties(SDL2 PROPERTIES IMPORTED_IMPLIB "${CMAKE_CURRENT_SOURCE_DIR}/../lib/public/SDL2.lib")
else()
	# Linux: the bundled linux/*.so files in this repo are 32-bit.
	# For x86_64 builds, provide 64-bit libraries (or system SDL2) and point these cache vars at them.
	set(SOURCESURGE_LINUX_VGUI_SO "${CMAKE_CURRENT_SOURCE_DIR}/../linux/release/vgui${CMAKE_SHARED_LIBRARY_SUFFIX}" CACHE FILEPATH "Path to Linux vgui shared library (match target arch)")
	set(SOURCESURGE_LINUX_SDL2_SO "${CMAKE_CURRENT_SOURCE_DIR}/../linux/libSDL2-2.0${CMAKE_SHARED_LIBRARY_SUFFIX}.0" CACHE FILEPATH "Path to Linux SDL2 shared library (match target arch)")

	# Prefer system SDL2 for x86_64 when the bundled 32-bit lib is not appropriate.
	# Never copy/link the bundled 32-bit SDL2 on 64-bit Linux.
	if (CMAKE_SIZEOF_VOID_P EQUAL 8)
		find_library(SOURCESURGE_SDL2_SYSTEM NAMES SDL2-2.0 SDL2)
		if (NOT SOURCESURGE_SDL2_SYSTEM)
			find_package(SDL2 QUIET)
			if (TARGET SDL2::SDL2)
				get_target_property(_sdl2_loc SDL2::SDL2 IMPORTED_LOCATION)
				if (_sdl2_loc)
					set(SOURCESURGE_SDL2_SYSTEM "${_sdl2_loc}")
				endif()
			endif()
		endif()
		if (NOT SOURCESURGE_SDL2_SYSTEM)
			message(FATAL_ERROR "64-bit SDL2 not found. Install libsdl2-dev (or provide a 64-bit SDL2) and reconfigure. Refusing to use the bundled 32-bit linux/libSDL2-2.0.so.0 on a 64-bit build.")
		endif()
		set_target_properties(SDL2 PROPERTIES IMPORTED_LOCATION "${SOURCESURGE_SDL2_SYSTEM}")
		message(STATUS "SourceSurge: using 64-bit SDL2 (${SOURCESURGE_SDL2_SYSTEM})")
	else()
		configure_file(${SOURCESURGE_LINUX_SDL2_SO} ${CMAKE_CURRENT_BINARY_DIR}/libSDL2-2.0${CMAKE_SHARED_LIBRARY_SUFFIX}.0 COPYONLY)
		set_target_properties(SDL2 PROPERTIES IMPORTED_LOCATION "${CMAKE_CURRENT_BINARY_DIR}/libSDL2-2.0${CMAKE_SHARED_LIBRARY_SUFFIX}.0")
	endif()

	# vgui: copy the selected .so next to the build so the linker resolves it like the original makefiles.
	# Only used when not linking FreeVGUI statically.
	if (NOT USE_STATIC_FREEVGUI)
		if (NOT EXISTS "${SOURCESURGE_LINUX_VGUI_SO}")
			message(FATAL_ERROR "Linux vgui.so not found at ${SOURCESURGE_LINUX_VGUI_SO}. Set SOURCESURGE_LINUX_VGUI_SO to a vgui.so matching the target architecture (the bundled linux/release/vgui.so is 32-bit).")
		endif()
		configure_file(${SOURCESURGE_LINUX_VGUI_SO} ${CMAKE_CURRENT_BINARY_DIR}/vgui${CMAKE_SHARED_LIBRARY_SUFFIX} COPYONLY)
		set_target_properties(vgui PROPERTIES IMPORTED_LOCATION "${CMAKE_CURRENT_BINARY_DIR}/vgui${CMAKE_SHARED_LIBRARY_SUFFIX}")
	else()
		message(STATUS "SourceSurge: using statically linked FreeVGUI (no prebuilt vgui.so needed).")
	endif()
endif()

# Optional Discord Rich Presence (enabled by default; requires discord-rpc library for target platform)
option(SOURCESURGE_DISCORD_RPC "Enable Discord Rich Presence integration" ON)
set(SOURCESURGE_DISCORD_RPC_AVAILABLE OFF)
if (SOURCESURGE_DISCORD_RPC)
	if (WIN32)
		set(SOURCESURGE_DISCORD_RPC_LIB "${CMAKE_CURRENT_SOURCE_DIR}/../lib/public/discord-rpc.lib")
		if (EXISTS "${SOURCESURGE_DISCORD_RPC_LIB}")
			set(SOURCESURGE_DISCORD_RPC_AVAILABLE ON)
		endif()
	else()
		find_library(SOURCESURGE_DISCORD_RPC_LIB NAMES discord-rpc libdiscord-rpc
			HINTS "${CMAKE_CURRENT_SOURCE_DIR}/../lib/public/linux64" "${CMAKE_CURRENT_SOURCE_DIR}/../lib/public")
		if (SOURCESURGE_DISCORD_RPC_LIB)
			set(SOURCESURGE_DISCORD_RPC_AVAILABLE ON)
		endif()
	endif()
	if (SOURCESURGE_DISCORD_RPC_AVAILABLE)
		message(STATUS "SourceSurge: Discord RPC enabled (${SOURCESURGE_DISCORD_RPC_LIB})")
	else()
		message(STATUS "SourceSurge: Discord RPC requested but library not found; building without Discord RPC (no-op stubs).")
	endif()
else()
	message(STATUS "SourceSurge: Discord RPC disabled by option.")
endif()

# End special case stuff for dynamic libraries included with the game

add_library(client SHARED)

set_target_properties(client PROPERTIES
	PREFIX "" INSTALL_RPATH "$ORIGIN")

set_common_properties(client)

target_include_directories(client PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}
	hl
	particleman
	../dlls
	../common
	../game_shared
	../public
	../pm_shared
	../engine
	../utils/vgui/include)

target_compile_definitions(client PRIVATE
	CLIENT_DLL
	HL_DLL
	$<$<BOOL:${SOURCESURGE_DISCORD_RPC_AVAILABLE}>:SOURCESURGE_DISCORD_RPC=1>)

target_link_libraries(client PRIVATE
	vgui
	$<$<PLATFORM_ID:Windows>:delayimp>
	$<$<PLATFORM_ID:Windows>:wsock32>
	SDL2
	$<$<BOOL:${SOURCESURGE_DISCORD_RPC_AVAILABLE}>:${SOURCESURGE_DISCORD_RPC_LIB}>)

if (UNIX)
	# Tell the linker to search for vgui.so and SDL2-2.0.so.0 in here
	target_link_directories(client PRIVATE ${CMAKE_CURRENT_BINARY_DIR})

	# Client calls OpenGL directly (e.g. bodycam.cpp). Link GL on Linux.
	find_package(OpenGL QUIET)
	if (TARGET OpenGL::GL)
		target_link_libraries(client PRIVATE OpenGL::GL)
	elseif (OPENGL_gl_LIBRARY)
		target_link_libraries(client PRIVATE ${OPENGL_gl_LIBRARY})
	else()
		find_library(SOURCESURGE_OPENGL_LIB NAMES GL)
		if (SOURCESURGE_OPENGL_LIB)
			target_link_libraries(client PRIVATE ${SOURCESURGE_OPENGL_LIB})
		else()
			message(FATAL_ERROR "OpenGL library not found. Install libgl-dev (mesa-common-dev) and reconfigure.")
		endif()
	endif()
endif()

target_link_options(client PRIVATE
	$<$<PLATFORM_ID:Darwin>:-framework Carbon>)

target_sources(client PRIVATE
	ammo.cpp
	ammohistory.cpp
	ammo_secondary.cpp
	battery.cpp
	cdll_int.cpp
	com_weapons.cpp
	death.cpp
	demo.cpp
	entity.cpp
	events.cpp
	ev_common.cpp
	ev_hldm.cpp
	flashlight.cpp
	GameStudioModelRenderer.cpp
	geiger.cpp
	health.cpp
	hud.cpp
	hud_speedometer.cpp
	hud_timer.cpp
	hud_msg.cpp
	hud_redraw.cpp
	hud_spectator.cpp
	hud_update.cpp
	input.cpp
	inputw32.cpp
	interpolation.cpp
	in_camera.cpp
	menu.cpp
	message.cpp
	saytext.cpp
	statusbar.cpp
	status_icons.cpp
	StudioModelRenderer.cpp
	studio_util.cpp
	text_message.cpp
	train.cpp
	tri.cpp
	util.cpp
	vgui_ClassMenu.cpp
	vgui_CustomObjects.cpp
	vgui_int.cpp
	vgui_MOTDWindow.cpp
	vgui_SchemeManager.cpp
	vgui_ScorePanel.cpp
	vgui_SpectatorPanel.cpp
	vgui_TeamFortressViewport.cpp
	vgui_teammenu.cpp
	view.cpp
	voice_status.cpp

	# SourceSurge mod sources (kept in sync with projects/vs2019/hl_cdll.vcxproj)
	bodycam.cpp
	hl_discord_rpc.cpp
	hud_duel1v1.cpp
	hud_edgebug.cpp
	hud_grapplecharge.cpp
	hud_hitfeedback.cpp
	hud_jumpstats.cpp
	hud_meleecharges.cpp
	hud_photo.cpp
	hud_points.cpp
	hud_scope.cpp
	hud_wavemode.cpp

	hl/hl_baseentity.cpp
	hl/hl_events.cpp
	hl/hl_objects.cpp
	hl/hl_weapons.cpp

	particleman/CBaseParticle.cpp
	particleman/CMiniMem.cpp
	particleman/CFrustum.cpp
	particleman/IParticleMan_Active.cpp

	../common/mathlib.cpp
	../common/parsemsg.cpp

	../dlls/crossbow.cpp
	../dlls/crowbar.cpp
	../dlls/egon.cpp
	../dlls/gauss.cpp
	../dlls/handgrenade.cpp
	../dlls/hornetgun.cpp
	../dlls/mp5.cpp
	../dlls/python.cpp
	../dlls/rpg.cpp
	../dlls/satchel.cpp
	../dlls/shotgun.cpp
	../dlls/squeakgrenade.cpp
	../dlls/tripmine.cpp
	../dlls/weapons_shared.cpp
	../dlls/glock.cpp

	../game_shared/filesystem_utils.cpp
	../game_shared/vgui_checkbutton2.cpp
	../game_shared/vgui_grid.cpp
	../game_shared/vgui_helpers.cpp
	../game_shared/vgui_listbox.cpp
	../game_shared/vgui_loadtga.cpp
	../game_shared/vgui_scrollbar2.cpp
	../game_shared/vgui_slider2.cpp
	../game_shared/voice_banmgr.cpp

	../pm_shared/pm_debug.cpp
	../pm_shared/pm_math.cpp
	../pm_shared/pm_shared.cpp

	../public/interface.cpp

	ammo.h
	ammohistory.h
	camera.h
	cl_dll.h
	cl_util.h
	com_weapons.h
	demo.h
	eventscripts.h
	ev_hldm.h
	GameStudioModelRenderer.h
	health.h
	hud.h
	hud_spectator.h
	interpolation.h
	in_defs.h
	kbutton.h
	particleman/CBaseParticle.h
	particleman/CFrustum.h
	particleman/IParticleMan_Active.h
	particleman/particleman.h
	particleman/particleman_internal.h
	particleman/CMiniMem.h
	StudioModelRenderer.h
	tri.h
	vgui_int.h
	vgui_SchemeManager.h
	vgui_ScorePanel.h
	vgui_SpectatorPanel.h
	view.h

	../common/beamdef.h
	../common/cl_entity.h
	../common/common_types.h
	../common/com_model.h
	../common/const.h
	../common/con_nprint.h
	../common/crc.h
	../common/cvardef.h
	../common/demo_api.h
	../common/director_cmds.h
	../common/dlight.h
	../common/dll_state.h
	../common/entity_state.h
	../common/entity_types.h
	../common/enums.h
	../common/event_api.h
	../common/event_args.h
	../common/event_flags.h
	../common/hltv.h
	../common/in_buttons.h
	../common/ivoicetweak.h
	../common/mathlib.h
	../common/netadr.h
	../common/net_api.h
	../common/parsemsg.h
	../common/particledef.h
	../common/Platform.h
	../common/PlatformHeaders.h
	../common/pmtrace.h
	../common/qfont.h
	../common/ref_params.h
	../common/r_efx.h
	../common/r_studioint.h
	../common/screenfade.h
	../common/Sequence.h
	../common/studio_event.h
	../common/triangleapi.h
	../common/usercmd.h
	../common/weaponinfo.h

	../dlls/cdll_dll.h

	../engine/APIProxy.h
	../engine/cdll_int.h
	../engine/custom.h
	../engine/customentity.h
	../engine/edict.h
	../engine/eiface.h
	../engine/progdefs.h
	../engine/progs.h
	../engine/shake.h
	../engine/studio.h

	../game_shared/filesystem_utils.h
	../game_shared/vgui_scrollbar2.h
	../game_shared/vgui_slider2.h
	../game_shared/voice_banmgr.h
	../game_shared/voice_status.h

	../pm_shared/pm_debug.h
	../pm_shared/pm_defs.h
	../pm_shared/pm_info.h
	../pm_shared/pm_materials.h
	../pm_shared/pm_movevars.h
	../pm_shared/pm_shared.h

	../public/interface.h)
