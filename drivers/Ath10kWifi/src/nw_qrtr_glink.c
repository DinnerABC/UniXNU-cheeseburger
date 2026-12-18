#include "lx_os.h"
#include "lx_plat.h"
#include "nw_qrtr.h"
#include "nw_snoc_abi.h"

extern const struct nw_snoc_ops *nw_snoc_get_ops(void);

static int g_glink_active;
/* [0]=tx_cnt [1]=rx_cnt [2]=last_rx_ver [3]=last_rx_type
 * [4]=last_ctrl_cmd [5]=last_svc [6]=last_inst [7]=wlfw_seen */
uint32_t nw_qrtr_diag[8];

static inline uint32_t rd32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint16_t rd16_le(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static void inspect_qrtr_pkt(const char *dir, const void *pkt, size_t len, int is_rx) {
    const uint8_t *b = (const uint8_t *)pkt;
    if (!b || len < 4) return;
    uint32_t ver = b[0], type = 0, sn = 0, sp = 0, dn = 0, dp = 0, psz = 0;
    size_t hl = 0;
    if (ver == 1 && len >= 32) {
        hl = 32;
        type = rd32_le(b + 4); sn = rd32_le(b + 8); sp = rd32_le(b + 12);
        psz = rd32_le(b + 20); dn = rd32_le(b + 24); dp = rd32_le(b + 28);
    } else if (ver == 3 && len >= 16) {
        hl = 16 + b[3];
        type = b[1]; psz = rd32_le(b + 4);
        sn = rd16_le(b + 8); sp = rd16_le(b + 10);
        dn = rd16_le(b + 12); dp = rd16_le(b + 14);
    }
    uint32_t cmd = 0, svc = 0, inst = 0, snode = 0, sport = 0;
    if (hl && hl + 20 <= len && type != 1) {
        const uint8_t *pl = b + hl;
        cmd = rd32_le(pl + 0); svc = rd32_le(pl + 4); inst = rd32_le(pl + 8);
        snode = rd32_le(pl + 12); sport = rd32_le(pl + 16);
    }
    if (is_rx) {
        nw_qrtr_diag[1]++;
        nw_qrtr_diag[2] = ver;
        nw_qrtr_diag[3] = type;
        if (cmd) {
            nw_qrtr_diag[4] = cmd;
            nw_qrtr_diag[5] = svc;
            nw_qrtr_diag[6] = inst;
            if (svc == 0x45u) nw_qrtr_diag[7]++;
        }
    } else {
        nw_qrtr_diag[0]++;
    }
    if ((is_rx ? nw_qrtr_diag[1] : nw_qrtr_diag[0]) <= 32) {
        if (cmd) {
            lx_log(6, "qrtr-%s: len=%zu v=%u t=%u %u:%x->%u:%x cmd=%u svc=0x%x inst=0x%x @%u:%x",
                   dir, len, ver, type, sn, sp, dn, dp, cmd, svc, inst, snode, sport);
        } else {
            lx_log(6, "qrtr-%s: len=%zu v=%u t=%u %u:%x->%u:%x psz=%u",
                   dir, len, ver, type, sn, sp, dn, dp, psz);
        }
    }
}

static int glink_xmit(void *ctx, const void *pkt, size_t len) {
    (void)ctx;
    const struct nw_snoc_ops *ops = nw_snoc_get_ops();
    if (!ops || !ops->glink_tx)
        return -ENOTCONN;
    inspect_qrtr_pkt("tx", pkt, len, 0);
    return ops->glink_tx(ops->glink_ctx, pkt, len);
}

int nw_qrtr_glink_start(void) {
    const struct nw_snoc_ops *ops = nw_snoc_get_ops();
    if (!ops || !ops->glink_tx) {
        lx_log(3, "qrtr-glink: glink_tx callback not set");
        return -ENODEV;
    }
    memset(nw_qrtr_diag, 0, sizeof(nw_qrtr_diag));
    g_glink_active = 1;
    nw_qrtr_set_endpoint(glink_xmit, NULL);
    return 0;
}

void nw_qrtr_glink_stop(void) {
    if (g_glink_active) {
        nw_qrtr_endpoint_down();
        g_glink_active = 0;
    }
}

void nw_qrtr_glink_poll(void) {
    const struct nw_snoc_ops *ops = nw_snoc_get_ops();
    if (g_glink_active && ops && ops->glink_poll)
        ops->glink_poll(ops->glink_ctx);
}

void nw_qrtr_glink_rx(const void *pkt, size_t len) {
    if (!g_glink_active || !pkt || !len)
        return;
    inspect_qrtr_pkt("rx", pkt, len, 1);
    nw_qrtr_rx(pkt, len);
}
