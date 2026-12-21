/* WiiConnect24 paused while the channel runs, and the Wi-Fi driver's roaming kept off (wifi.c). */
#ifndef IAC_WIFI_H
#define IAC_WIFI_H

/* At start-up: asks IOS to pause WiiConnect24's background scheduler (does not wait). */
void wifi_wc24_suspend(void);
/* Before leaving: the scheduler as it was. */
void wifi_wc24_resume(void);
/* What became of the pause, for the log. */
const char *wifi_wc24_status(void);
/* After the network is up: on Wi-Fi, turns the driver's roaming scan off and keeps it off. */
void wifi_roam_guard_start(void);

#endif
