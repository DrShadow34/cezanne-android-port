// SPDX-License-Identifier: BSD-3-Clause
/*
 * Driver interaction with MediaTek's gen4m Wi-Fi driver: wpa_supplicant's
 * private library (the "DRIVER <command>" interface Android's Wi-Fi service
 * uses for SETSUSPENDMODE, RXFILTER-*, COUNTRY, BTCOEX*, ...).
 *
 * The driver takes the commands as text through SIOCDEVPRIVATE + 1
 * (gl_init.c wlanDoPrivIOCTL() -> priv_support_driver_cmd(), struct
 * android_wifi_priv_cmd), the answer comes back in the same buffer. After
 * AOSP's hardware/broadcom/wlan/bcmdhd/wpa_supplicant_8_lib, without its
 * "HANGED" event after failed commands: gen4m refuses the commands it does
 * not know, and that must not restart Wi-Fi.
 */
#include "includes.h"

#include <net/if.h>
#include <sys/ioctl.h>

#include "common.h"
#include "driver_nl80211.h"
#include "linux_ioctl.h"
#include "wpa_ctrl.h"
#include "wpa_supplicant_i.h"

#ifndef WPA_EVENT_DRIVER_STATE
#define WPA_EVENT_DRIVER_STATE "CTRL-EVENT-DRIVER-STATE "
#endif

struct android_wifi_priv_cmd {
	char *buf;
	int used_len;
	int total_len;
};

int wpa_driver_nl80211_driver_cmd(void *priv, char *cmd, char *buf, size_t buf_len)
{
	struct i802_bss *bss = priv;
	struct wpa_driver_nl80211_data *drv = bss->drv;
	struct android_wifi_priv_cmd priv_cmd;
	struct ifreq ifr;
	int ret = 0;

	if (os_strcasecmp(cmd, "STOP") == 0) {
		linux_set_iface_flags(drv->global->ioctl_sock, bss->ifname, 0);
		wpa_msg(drv->ctx, MSG_INFO, WPA_EVENT_DRIVER_STATE "STOPPED");
	} else if (os_strcasecmp(cmd, "START") == 0) {
		linux_set_iface_flags(drv->global->ioctl_sock, bss->ifname, 1);
		wpa_msg(drv->ctx, MSG_INFO, WPA_EVENT_DRIVER_STATE "STARTED");
	} else if (os_strcasecmp(cmd, "MACADDR") == 0) {
		u8 macaddr[ETH_ALEN] = {};

		ret = linux_get_ifhwaddr(drv->global->ioctl_sock, bss->ifname, macaddr);
		if (!ret)
			ret = os_snprintf(buf, buf_len, "Macaddr = " MACSTR "\n",
					  MAC2STR(macaddr));
	} else {
		/* gen4m: PRIV_CMD_SIZE, larger requests are -EINVAL */
		char drv_buf[512];

		if (os_strlen(cmd) + 1 > sizeof(drv_buf))
			return -1;
		os_memset(drv_buf, 0, sizeof(drv_buf));
		os_strlcpy(drv_buf, cmd, sizeof(drv_buf));
		os_memset(&ifr, 0, sizeof(ifr));
		os_memset(&priv_cmd, 0, sizeof(priv_cmd));
		os_strlcpy(ifr.ifr_name, bss->ifname, IFNAMSIZ);
		priv_cmd.buf = drv_buf;
		priv_cmd.used_len = sizeof(drv_buf);
		priv_cmd.total_len = sizeof(drv_buf);
		ifr.ifr_data = (void *)&priv_cmd;

		ret = ioctl(drv->global->ioctl_sock, SIOCDEVPRIVATE + 1, &ifr);
		if (ret < 0) {
			wpa_printf(MSG_INFO, "%s: %s: driver command \"%s\" failed: %s",
				   __func__, bss->ifname, cmd, strerror(errno));
		} else {
			drv_buf[sizeof(drv_buf) - 1] = '\0';
			os_strlcpy(buf, drv_buf, buf_len);
			ret = os_strlen(buf);
			wpa_printf(MSG_DEBUG, "%s: \"%s\" -> \"%s\"", __func__, cmd, buf);
		}
	}
	return ret;
}

/* P2P power save / NoA / WPS IEs: not through private commands on gen4m */
int wpa_driver_set_p2p_noa(void *priv, u8 count, int start, int duration)
{
	return 0;
}

int wpa_driver_get_p2p_noa(void *priv, u8 *buf, size_t len)
{
	return 0;
}

int wpa_driver_set_p2p_ps(void *priv, int legacy_ps, int opp_ps, int ctwindow)
{
	return -1;
}

int wpa_driver_set_ap_wps_p2p_ie(void *priv, const struct wpabuf *beacon,
				 const struct wpabuf *proberesp,
				 const struct wpabuf *assocresp)
{
	return 0;
}
