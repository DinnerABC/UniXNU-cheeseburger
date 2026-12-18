// SPDX-License-Identifier: BSD-2-Clause-Patent
// MSM8998 MPSS Q6v5 boot + APSS<->MPSS SMEM GLINK ("IPCRTR") transport for WCN3990 Wi-Fi.
#pragma once
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

struct CbModemCallbacks {
    int (*rpm_send)(uint32_t type, uint32_t resource, uint32_t key, uint32_t val);
    int (*scm_assign)(uint64_t phys, size_t size, uint64_t *srcvm,
                      const int *dst_vmids, const int *dst_perms, unsigned int dst_cnt);
    void (*logf)(int level, const char *fmt, ...);
};

struct CbModemStatus {
    uint32_t stage;      // 0=idle 1=rpm 2=clks 3=axi 4=ufs 5=mba 6=meta 7=segs 8=auth 9=ready 10=glink
    int32_t err;
    uint32_t pbl_status;
    uint32_t mba_status;
    uint32_t segs_loaded;
    uint32_t glink_open;
    uint32_t glink_tx_cnt;
    uint32_t glink_rx_cnt;
    uint32_t smp2p_bits;
};

int cb_modem_boot_and_glink_start(const struct CbModemCallbacks *cb, struct CbModemStatus *st);
int cb_modem_glink_tx(const void *pkt, size_t len);
void cb_modem_glink_poll(void (*rx_cb)(const void *pkt, size_t len));
void cb_modem_get_status(struct CbModemStatus *st);
size_t cb_modem_read_ssr_reason(char *out, size_t cap);

#ifdef __cplusplus
}
#endif
