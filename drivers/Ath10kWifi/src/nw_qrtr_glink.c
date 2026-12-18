#include "lx_os.h"
#include "lx_plat.h"
#include "nw_qrtr.h"
#include "nw_snoc_abi.h"

extern const struct nw_snoc_ops *nw_snoc_get_ops(void);

static int g_glink_active;

static int glink_xmit(void *ctx, const void *pkt, size_t len) {
    (void)ctx;
    const struct nw_snoc_ops *ops = nw_snoc_get_ops();
    if (!ops || !ops->glink_tx)
        return -ENOTCONN;
    return ops->glink_tx(ops->glink_ctx, pkt, len);
}

int nw_qrtr_glink_start(void) {
    const struct nw_snoc_ops *ops = nw_snoc_get_ops();
    if (!ops || !ops->glink_tx) {
        lx_log(3, "qrtr-glink: glink_tx callback not set");
        return -ENODEV;
    }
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
    nw_qrtr_rx(pkt, len);
}
