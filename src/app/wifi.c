/* The Wii's network services beside the sockets (ported from melee-wii's wii/src/wifi.c):
 *
 * - WiiConnect24's background scheduler (/dev/net/kd/request), paused while the channel runs.
 *   With WiiConnect24 on, the Wii sends and downloads every 1-10 minutes in the background, which
 *   the SDK's manual says can worsen network response and NAND access (NWC24SuspendScheduler,
 *   WiiConnect24 Programming Manual, 8.1). It is resumed, as it was, on every way out.
 * - The Wi-Fi driver's roaming (/dev/wl0), turned off and kept off while on Wi-Fi. While
 *   associated, IOS's Broadcom WL driver scans for a better access point about every 10 s, and
 *   each scan stalls the connection: streams stutter and downloads slow. */
#include "app/wifi.h"

#ifdef HW_RVL

#include <gccore.h>
#include <malloc.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "core/platform.h"
#include "wl/platform/platform.h"

#define KD_PATH "/dev/net/kd/request"
#define KD_SUSPEND_SCHEDULER 1
#define KD_RESUME_SCHEDULER 3

#define NCD_PATH "/dev/net/ncd/manage"
#define NCD_GET_CONFIG 3 /* the settings in use (IOS's copy) */
#define NCD_PROFILES 3
#define NCD_PROFILE_SIZE 2332
#define NCD_HEADER_SIZE 8
#define NCD_FLAG_IS_WIRED 0x01
#define NCD_FLAG_SELECTED 0x80

/* ---- WiiConnect24's scheduler ------------------------------------------------------------- */

static u32 s_suspend_out[8] __attribute__((aligned(32)));
static volatile int s_suspend_state; /* 0 not asked, 1 asked, 2 paused, -1 failed */
static volatile s32 s_suspend_result;

static s32 kd_command(int command)
{
	static u32 out[8] __attribute__((aligned(32)));
	s32 fd = IOS_Open(KD_PATH, 0);
	if (fd < 0)
		return fd;
	memset(out, 0, sizeof out);
	s32 res = IOS_Ioctl(fd, command, NULL, 0, out, sizeof out);
	IOS_Close(fd);
	return res < 0 ? res : (s32)out[0];
}

static s32 suspend_done(s32 result, void *fd)
{
	s32 previous = (s32)s_suspend_out[0];
	if (result < 0 || previous < 0) {
		s_suspend_result = result < 0 ? result : previous;
		s_suspend_state = -1;
	} else {
		s_suspend_result = previous; /* 0: it was running; >0: it was paused already */
		s_suspend_state = 2;
	}
	IOS_CloseAsync((s32)fd, NULL, NULL);
	return 0;
}

/* Asks IOS to pause the scheduler and goes on: if a send or download is under way, the pause
 * comes when it has finished (seconds, at worst). */
void wifi_wc24_suspend(void)
{
	if (s_suspend_state != 0)
		return;
	s32 fd = IOS_Open(KD_PATH, 0);
	if (fd < 0) {
		s_suspend_state = -1;
		s_suspend_result = fd;
		WL_LOG_W("NET", "wc24: could not open %s (%d): scheduler left as it is", KD_PATH, (int)fd);
		return;
	}
	memset(s_suspend_out, 0, sizeof s_suspend_out);
	s_suspend_state = 1;
	if (IOS_IoctlAsync(fd, KD_SUSPEND_SCHEDULER, NULL, 0, s_suspend_out, sizeof s_suspend_out,
			suspend_done, (void *)fd) < 0) {
		s_suspend_state = -1;
		IOS_Close(fd);
		WL_LOG_W("NET", "wc24: could not ask for the scheduler's pause");
	}
}

void wifi_wc24_resume(void)
{
	/* KD counts pauses (the suspend answers with the count before it), so one resume undoes
	 * exactly this channel's pause: a scheduler that something else paused stays paused. */
	if (s_suspend_state == 2) {
		kd_command(KD_RESUME_SCHEDULER);
		s_suspend_state = 0;
	}
}

const char *wifi_wc24_status(void)
{
	static char text[64];
	switch (s_suspend_state) {
	case 2:
		snprintf(text, sizeof text, "WiiConnect24 scheduler: paused (%s)",
			s_suspend_result == 0 ? "it was running" : "it was paused already");
		break;
	case 1:
		snprintf(text, sizeof text, "WiiConnect24 scheduler: pause asked, not done yet");
		break;
	case -1:
		snprintf(text, sizeof text, "WiiConnect24 scheduler: not paused (error %d)", (int)s_suspend_result);
		break;
	default:
		snprintf(text, sizeof text, "WiiConnect24 scheduler: not paused");
		break;
	}
	return text;
}

/* ---- the connection in use: Wi-Fi or wired ------------------------------------------------ */

/* 1 Wi-Fi, 0 wired, -1 unknown: the selected profile of IOS's copy of the network settings */
static int link_is_wifi(void)
{
	static u32 result[8] __attribute__((aligned(32)));
	static ioctlv vec[2] __attribute__((aligned(32)));
	const u32 len = NCD_HEADER_SIZE + NCD_PROFILES * NCD_PROFILE_SIZE;
	u8 *buf = memalign(32, (len + 31) & ~31u);
	int wifi = -1;
	if (!buf)
		return -1;
	s32 fd = IOS_Open(NCD_PATH, 0);
	if (fd >= 0) {
		memset(result, 0, sizeof result);
		vec[0].data = buf;
		vec[0].len = len;
		vec[1].data = result;
		vec[1].len = sizeof result;
		s32 res = IOS_Ioctlv(fd, NCD_GET_CONFIG, 0, 2, vec);
		IOS_Close(fd);
		if (res >= 0 && (s32)result[0] == 0) {
			for (int i = 0; i < NCD_PROFILES; i++) {
				const u8 *profile = buf + NCD_HEADER_SIZE + i * NCD_PROFILE_SIZE;
				if (profile[0] & NCD_FLAG_SELECTED) {
					wifi = (profile[0] & NCD_FLAG_IS_WIRED) ? 0 : 1;
					break;
				}
			}
		}
	}
	free(buf);
	return wifi;
}

/* ---- the Wi-Fi driver (/dev/wl0): turning roaming off ------------------------------------- */

/* The driver has one switch for roaming, the "roam_off" iovar. A title cannot reach it in memory
 * (IOS keeps the WL image out of the processor's view), but it can command the driver: open
 * /dev/wl0 and send the Broadcom WLC command WLC_SET_VAR "roam_off" = 1.
 *
 * The command format (reverse-engineered from WD): IOS_Ioctl number 1 carries a WLC command, but
 * its input is an IOS "iobuf", not a flat buffer -- one or more nodes, each {next at +0x00, data
 * pointer at +0x10, u16 length at +0x16}. The module gathers the nodes' data into [cmd, _, len at
 * +8, _,_,_, payload at +0x18] and runs the command, writing any result back into the node data.
 * A flat buffer is walked as a node and its bytes followed as pointers, which hangs IOS. So one
 * node is hand-built whose data pointer is the physical address of a payload right after it, and
 * it is driven asynchronously with a timeout and a settle delay (back-to-back reuse of the buffer
 * raced and crashed IOS; the delay fixes that). */
#define WL_PATH "/dev/wl0"
#define WL_IOCTL_WLC 1    /* IOS_Ioctl number for a WLC command */
#define WLC_GET_VAR 0x106 /* read an iovar by name (payload: name, then the value back) */
#define WLC_SET_VAR 0x107 /* write an iovar (payload: name\0 then the value) */
#define VIRT_TO_PHYS(x) ((u32)(x) & 0x3FFFFFFFu)

/* node (0x20) then payload (0x40): one physically contiguous, cache-aligned block */
static u8 s_wl_io[0x60] __attribute__((aligned(32)));
static volatile int s_wl_async_done;
static volatile s32 s_wl_async_res;

static s32 wl_async_cb(s32 result, void *ud)
{
	(void)ud;
	s_wl_async_res = result;
	s_wl_async_done = 1;
	return 0;
}

/* Runs WLC command `cmd` through a single-node iobuf. `name` is the iovar for GET_VAR/SET_VAR;
 * `setval` >= 0 is written as the value byte after name\0 (SET), -1 for none (GET). `inner` is
 * the payload length. Returns the async result (0 ok, -200 timeout, -100 submit failed). A GET's
 * reply is left in the payload at s_wl_io + 0x20 + 0x18. */
static s32 wl_do(s32 fd, u32 cmd, u32 inner, const char *name, int setval)
{
	u8 *node = s_wl_io;
	u8 *data = s_wl_io + 0x20;

	memset(s_wl_io, 0, sizeof s_wl_io);
	*(u32 *)(node + 0x00) = 0;                   /* next = NULL */
	*(u32 *)(node + 0x10) = VIRT_TO_PHYS(data);  /* data pointer (physical) */
	*(u16 *)(node + 0x16) = (u16)(0x18 + inner); /* node data length */
	*(u32 *)(data + 0x00) = cmd;
	*(u32 *)(data + 0x08) = inner;
	if (name) {
		strcpy((char *)(data + 0x18), name);
		if (setval >= 0)
			data[0x18 + strlen(name) + 1] = (u8)setval;
	}
	DCFlushRange(s_wl_io, sizeof s_wl_io);

	s_wl_async_done = 0;
	s_wl_async_res = 0;
	if (IOS_IoctlAsync(fd, WL_IOCTL_WLC, s_wl_io, sizeof s_wl_io, NULL, 0, wl_async_cb, NULL) < 0)
		return -100;
	for (int waited = 0; waited < 2000 && !s_wl_async_done; waited++)
		usleep(1000);
	if (!s_wl_async_done)
		return -200;
	DCInvalidateRange(s_wl_io, sizeof s_wl_io);
	/* The reply's write-back and IOS's book-keeping finish after the callback fires. */
	usleep(20000);
	return s_wl_async_res;
}

/* 1 roaming is off (already, or turned off and confirmed), 0 it is on and would not turn off,
 * -1 the driver could not be reached. May block a few seconds on a stuck driver. */
static int roam_guard(void)
{
	const volatile u32 *d = (const volatile u32 *)(s_wl_io + 0x20);
	s32 fd = IOS_Open(WL_PATH, 0);
	if (fd < 0)
		return -1;
	s32 r = wl_do(fd, WLC_GET_VAR, 0x20, "roam_off", -1);
	if (r == 0 && d[0x18 / 4] != 0) {
		IOS_Close(fd);
		return 1;
	}
	wl_do(fd, WLC_SET_VAR, 0x0D, "roam_off", 1); /* name (9) + value (4) */
	r = wl_do(fd, WLC_GET_VAR, 0x20, "roam_off", -1);
	IOS_Close(fd);
	return (r == 0 && d[0x18 / 4] != 0) ? 1 : 0;
}

/* The driver sets roam_off back to 0 on every (re)association, so a low-priority thread checks
 * it again every few seconds while the channel runs (two cheap ioctls when it is still off). */
#define ROAM_CHECK_US (5u * 1000u * 1000u)

static iac_thread s_roam_thread;
static volatile int s_roam_started;

static void *roam_thread(void *arg)
{
	(void)arg;
	int was_off = -1, failures = 0;
	for (;;) {
		int r = roam_guard();
		if (r < 0) {
			WL_LOG_W("NET", "wifi: %s could not be opened: roaming left as it is", WL_PATH);
			return NULL;
		}
		if (r != was_off) {
			if (r)
				WL_LOG_I("NET", "wifi: roaming off%s", was_off == 0 ? " (again)" : "");
			else
				WL_LOG_W("NET", "wifi: roaming is on and would not turn off");
			was_off = r;
		}
		if (!r && ++failures >= 5) {
			WL_LOG_W("NET", "wifi: giving up on turning roaming off");
			return NULL;
		}
		if (r)
			failures = 0;
		usleep(ROAM_CHECK_US);
	}
}

void wifi_roam_guard_start(void)
{
	if (s_roam_started)
		return;
	int wifi = link_is_wifi();
	if (wifi == 0) {
		WL_LOG_I("NET", "wifi: wired connection, roaming not touched");
		return;
	}
	s_roam_started = 1;
	/* Below the UI and the network thread: it only sleeps and makes short IOS calls. */
	if (plat_thread_create(&s_roam_thread, roam_thread, NULL, 16 * 1024, 20) != 0) {
		WL_LOG_W("NET", "wifi: could not start the roaming guard");
		s_roam_started = 0;
	}
}

#else /* host build: no IOS */

void wifi_wc24_suspend(void) {}
void wifi_wc24_resume(void) {}
const char *wifi_wc24_status(void) { return "WiiConnect24 scheduler: not on this platform"; }
void wifi_roam_guard_start(void) {}

#endif
