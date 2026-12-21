# The Wii platform layer the channel builds on: the parts of WiiLibs (github.com/wize-logic/WiiLibs,
# MIT, LICENSE here) that the app and spike_mem link, copied here.
# Headers are included as "wl/<module>/<file>.h". Wii only.
#   wiilib_base     - results, asserts, logging, arena, hashes, UTF-8
#   wiilib_codec    - the GX texture encoder (wl_gxc_*)
#   wiilib_platform - video, GX, threads, SD files, input, audio out, tagged memory, the SD log, exit

set(WIILIB_WARNINGS -Wall -Wextra -Wshadow -Wconversion -Wstrict-prototypes -Wmissing-prototypes
	-Wvla -Wundef)

add_library(wiilib_base STATIC
	wl/base/arena.c wl/base/base.c wl/base/hash.c wl/base/log.c wl/base/utf8.c)
target_compile_options(wiilib_base PRIVATE ${WIILIB_WARNINGS} -ffp-contract=off)
target_include_directories(wiilib_base PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
add_library(wiilib::base ALIAS wiilib_base)

add_library(wiilib_codec STATIC wl/codec/gx_tex.c)
target_compile_options(wiilib_codec PRIVATE ${WIILIB_WARNINGS} -ffp-contract=off)
target_link_libraries(wiilib_codec PUBLIC wiilib_base)
add_library(wiilib::codec ALIAS wiilib_codec)

add_library(wiilib_platform STATIC
	wl/platform/gx_common.c wl/platform/mem.c wl/platform/mem_heap.c wl/platform/present.c
	wl/platform/stack.c wl/platform/tev.c
	wl/platform/wii/audio_wii.c wl/platform/wii/exit_wii.c wl/platform/wii/fs_wii.c
	wl/platform/wii/gx_wii.c wl/platform/wii/input_wii.c wl/platform/wii/log_wii.c
	wl/platform/wii/mem_wii.c wl/platform/wii/tev_wii.c wl/platform/wii/thread_wii.c
	wl/platform/wii/video_wii.c)
target_compile_options(wiilib_platform PRIVATE ${WIILIB_WARNINGS})
target_link_libraries(wiilib_platform PUBLIC wiilib_base fat wiikeyboard wiiuse bte aesnd asnd ogc m)
# devkitPPC's sched_yield is an ENOSYS stub: thread_wii.c's __wrap_sched_yield yields.
target_link_options(wiilib_platform INTERFACE "LINKER:--wrap=sched_yield")
add_library(wiilib::platform ALIAS wiilib_platform)
