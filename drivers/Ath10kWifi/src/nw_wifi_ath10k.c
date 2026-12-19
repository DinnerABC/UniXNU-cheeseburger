#include "lx_pci.h"
#include "lx_plat.h"
#include <net/mac80211.h>
#include "nw_qrtr.h"
#include "nw_mainline.h"
#include "nw_wifi.h"
#include "nw_board.h"
#include "nw_events.h"
#include "nw_control_endpoint.h"
#include "nw_snoc_abi.h"

extern int lx_init_cfg80211_init(void);
extern int lx_init_ieee80211_init(void);
extern void lx_exit_cfg80211_exit(void);
extern void lx_exit_ieee80211_exit(void);
extern int nw_qrtr_glink_start(void);
extern void nw_qrtr_glink_stop(void);
extern void nw_qrtr_glink_poll(void);
extern int nw_snoc_start_probe(void);
extern void nw_snoc_stop_remove(void);
extern void nw_snoc_set_poll_mode(int enabled);

extern unsigned int ath10k_debug_mask;

const struct nw_board *nw_board;
struct nw_wifi_stats nw_wifi_stats;
static struct ieee80211_hw *g_hw;
static bool cfg_started, mac_started, qrtr_started, snoc_started;

void nw_wifi_hw_ready(struct ieee80211_hw *hw) {
    g_hw = hw;
    if (hw)
        nw_wifi_stats.stage = 3;
}

void nw_wifi_tx_reasons(char *b, int n) {
    if (b && n > 0) b[0] = 0;
}

void nw_wifi_link_state(char *text, int size) {
    if (!text || size <= 0) return;
    struct nw_wifi_status st;
    nw_wifi_status_get(&st);
    if (!g_hw || st.state != NW_STA_UP) {
        text[0] = 0;
        return;
    }
    snprintf(text, size, "freq %u rssi %d", st.freq_mhz, (int)st.signal_dbm);
}

static int hexval(char c) {
    return c >= '0' && c <= '9' ? c - '0' :
           c >= 'a' && c <= 'f' ? c - 'a' + 10 :
           c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

void nw_board_mac(u8 *a) {
    static u8 made[6];
    static int have;
    const u8 *d;
    size_t n;
    if (!have && lx_plat && lx_plat->fw_get && !lx_plat->fw_get("wlan_mac.bin", &d, &n)) {
        size_t s = 0;
        for (size_t i = 0; i < n; i++)
            if (d[i] == '=') s = i + 1;
        u8 m[6] = {0};
        size_t k = 0;
        for (size_t i = s; i < n && k < 12; i++) {
            int v = hexval((char)d[i]);
            if (v < 0) { if (k) break; continue; }
            m[k / 2] = (u8)(k & 1 ? (m[k / 2] << 4) | v : v);
            k++;
        }
        if (k == 12 && is_valid_ether_addr(m)) {
            memcpy(made, m, 6);
            have = 1;
            lx_log(6, "wifi: address from wlan_mac.bin");
        }
    }
    if (!have) {
        for (int i = 0; i < 6; i++)
            made[i] = (u8)(lx_random_u32() ^ (lx_now_ms() >> (i * 3)));
        made[0] = (made[0] & 0xfe) | 0x02;
        have = 1;
        lx_log(4, "wifi: using generated local MAC address");
    }
    memcpy(a, made, 6);
}

void nw_wifi_irq_mode(int delivered) { nw_snoc_set_poll_mode(!delivered); }
void nw_wifi_poll(void) {
    nw_qrtr_glink_poll();
    nw_mainline_poll();
    nw_wifi_control_poll();
}

void nw_wifi_irq_pending(uint32_t vectors) {
    if (!nw_board) return;
    while (vectors) {
        unsigned bit = (unsigned)__builtin_ctz(vectors);
        vectors &= vectors - 1;
        lx_irq_raise(nw_board->irq_base + (int)bit);
    }
}

unsigned nw_wifi_wait_ms(unsigned maximum) {
    return nw_mainline_pending() || nw_wifi_control_pending() ? 0 : lx_next_wait_ms(maximum);
}

void nw_wifi_set_platform(const struct lx_platform *p) { lx_plat = p; }

int nw_wifi_start(const struct lx_platform *p, const struct nw_board *b) {
    lx_plat = p;
    nw_board = b;
    /* Enable QMI | BOOT | HTC | WMI debug logs for bring-up diagnostics */
    ath10k_debug_mask = 0x00200026u;
    nw_wifi_buffer_pool_configure(1024 * 1024);
    lx_root_init();
    nw_qrtr_init();
    int r = nw_mainline_init();
    if (r) goto fail;
    r = lx_init_cfg80211_init();
    if (r) goto fail;
    cfg_started = true;
    r = lx_init_ieee80211_init();
    if (r) goto fail;
    mac_started = true;
    r = nw_qrtr_glink_start();
    if (r) goto fail;
    qrtr_started = true;
    nw_wifi_stats.stage = 1;
    r = nw_snoc_start_probe();
    if (r) goto fail;
    snoc_started = true;
    nw_wifi_stats.stage = 2;
    return 0;
fail:
    nw_wifi_stats.last_err = r;
    nw_wifi_stop();
    lx_log(3, "wifi: ath10k snoc start failed: %d", r);
    return r;
}

int nw_wifi_step(void) {
    static unsigned last_frames;
    nw_qrtr_glink_poll();
    nw_wifi_control_poll();
    lx_pump();
    nw_mainline_run();
    const unsigned f = nw_wifi_stats.frames;
    const int moved = f != last_frames;
    last_frames = f;
    return moved || nw_mainline_pending() || nw_wifi_control_pending() || lx_next_wait_ms(1000) == 0;
}

void nw_wifi_stop(void) {
    nw_mainline_shutdown();
    nw_wifi_control_shutdown();
    if (snoc_started) { nw_snoc_stop_remove(); snoc_started = false; }
    if (qrtr_started) { nw_qrtr_glink_stop(); qrtr_started = false; }
    if (mac_started) { lx_exit_ieee80211_exit(); mac_started = false; }
    if (cfg_started) { lx_exit_cfg80211_exit(); cfg_started = false; }
    g_hw = NULL;
    nw_wifi_buffer_pool_configure(0);
}
