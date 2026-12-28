#include "sdkconfig.h"

#if CONFIG_GATEWAY_BLE_ENABLE

#include "ble_gateway.h"

#include "esp_log.h"
#include "host/ble_att.h"
#include "host/ble_gatt.h"
#include "host/ble_hs.h"
#include "host/ble_uuid.h"
#include "os/os_mbuf.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#include <string.h>

static const char *TAG = "ble_gatt_svr";

/* Exported attribute value handles used by ble_gateway.c */
uint16_t g_ble_gw_prov_status_val_handle = 0;
uint16_t g_ble_gw_dev_status_val_handle  = 0;
uint16_t g_ble_gw_ops_ack_val_handle     = 0;

/* Internal bridge hooks implemented in ble_gateway.c */
extern int ble_gw_on_prov_write(uint16_t conn_handle, const char *data, size_t len);
extern int ble_gw_on_ops_write(uint16_t conn_handle, const char *data, size_t len);
extern int ble_gw_read_prov_status(char *out_buf, size_t out_cap, size_t *out_len);
extern int ble_gw_read_device_status(char *out_buf, size_t out_cap, size_t *out_len);
extern int ble_gw_read_ops_result(uint16_t conn_handle, char *out_buf, size_t out_cap, size_t *out_len);

/*
 * Custom 128-bit UUIDs (little-endian byte order for BLE_UUID128_INIT):
 * Base: e7a1XXXX-4c9b-4f8a-9b2d-3e1c5a7d0001
 */
static const ble_uuid128_t s_uuid_prov_svc = BLE_UUID128_INIT(
    0x01, 0x00, 0x7d, 0x5a, 0x1c, 0x3e, 0x2d, 0x9b,
    0x8a, 0x4f, 0x9b, 0x4c, 0x01, 0x00, 0xa1, 0xe7);

static const ble_uuid128_t s_uuid_prov_write = BLE_UUID128_INIT(
    0x01, 0x00, 0x7d, 0x5a, 0x1c, 0x3e, 0x2d, 0x9b,
    0x8a, 0x4f, 0x9b, 0x4c, 0x02, 0x00, 0xa1, 0xe7);

static const ble_uuid128_t s_uuid_prov_status = BLE_UUID128_INIT(
    0x01, 0x00, 0x7d, 0x5a, 0x1c, 0x3e, 0x2d, 0x9b,
    0x8a, 0x4f, 0x9b, 0x4c, 0x03, 0x00, 0xa1, 0xe7);

static const ble_uuid128_t s_uuid_ops_svc = BLE_UUID128_INIT(
    0x01, 0x00, 0x7d, 0x5a, 0x1c, 0x3e, 0x2d, 0x9b,
    0x8a, 0x4f, 0x9b, 0x4c, 0x10, 0x00, 0xa1, 0xe7);

static const ble_uuid128_t s_uuid_dev_status = BLE_UUID128_INIT(
    0x01, 0x00, 0x7d, 0x5a, 0x1c, 0x3e, 0x2d, 0x9b,
    0x8a, 0x4f, 0x9b, 0x4c, 0x11, 0x00, 0xa1, 0xe7);

static const ble_uuid128_t s_uuid_ops_cmd = BLE_UUID128_INIT(
    0x01, 0x00, 0x7d, 0x5a, 0x1c, 0x3e, 0x2d, 0x9b,
    0x8a, 0x4f, 0x9b, 0x4c, 0x12, 0x00, 0xa1, 0xe7);

static const ble_uuid128_t s_uuid_ops_ack = BLE_UUID128_INIT(
    0x01, 0x00, 0x7d, 0x5a, 0x1c, 0x3e, 0x2d, 0x9b,
    0x8a, 0x4f, 0x9b, 0x4c, 0x13, 0x00, 0xa1, 0xe7);

static const ble_uuid128_t s_uuid_ops_result = BLE_UUID128_INIT(
    0x01, 0x00, 0x7d, 0x5a, 0x1c, 0x3e, 0x2d, 0x9b,
    0x8a, 0x4f, 0x9b, 0x4c, 0x14, 0x00, 0xa1, 0xe7);

static int gatt_chr_access_prov_write(uint16_t conn_handle,
                                      uint16_t attr_handle,
                                      struct ble_gatt_access_ctxt *ctxt,
                                      void *arg)
{
    (void)attr_handle;
    (void)arg;

    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    uint16_t om_len = OS_MBUF_PKTLEN(ctxt->om);
    if (om_len == 0U || om_len > BLE_PROV_MAX_JSON_LEN) {
        ESP_LOGW(TAG, "Prov Write rejected: invalid len=%u", (unsigned)om_len);
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }

    char buf[BLE_PROV_MAX_JSON_LEN + 1U];
    uint16_t copied = 0;
    int rc = ble_hs_mbuf_to_flat(ctxt->om, buf, BLE_PROV_MAX_JSON_LEN, &copied);
    if (rc != 0 || copied != om_len) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    buf[copied] = '\0';

    /* Never log buf contents (may contain Wi-Fi password) */
    int att_rc = ble_gw_on_prov_write(conn_handle, buf, copied);
    memset(buf, 0, sizeof(buf));
    return att_rc;
}

static int gatt_chr_access_prov_status(uint16_t conn_handle,
                                       uint16_t attr_handle,
                                       struct ble_gatt_access_ctxt *ctxt,
                                       void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;

    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    char buf[BLE_GW_PROV_STATUS_MAX_LEN + 1U];
    size_t len = 0;
    int rc = ble_gw_read_prov_status(buf, sizeof(buf), &len);
    if (rc != 0) {
        return rc;
    }

    int om_rc = os_mbuf_append(ctxt->om, buf, (uint16_t)len);
    return (om_rc == 0) ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static int gatt_chr_access_dev_status(uint16_t conn_handle,
                                      uint16_t attr_handle,
                                      struct ble_gatt_access_ctxt *ctxt,
                                      void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;

    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    char buf[BLE_NOTIFY_MAX_PAYLOAD + 1U];
    size_t len = 0;
    int rc = ble_gw_read_device_status(buf, sizeof(buf), &len);
    if (rc != 0) {
        return rc;
    }

    int om_rc = os_mbuf_append(ctxt->om, buf, (uint16_t)len);
    return (om_rc == 0) ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static int gatt_chr_access_ops_cmd(uint16_t conn_handle,
                                   uint16_t attr_handle,
                                   struct ble_gatt_access_ctxt *ctxt,
                                   void *arg)
{
    (void)attr_handle;
    (void)arg;

    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    uint16_t om_len = OS_MBUF_PKTLEN(ctxt->om);
    if (om_len == 0U || om_len > BLE_GW_OPS_CMD_MAX_LEN) {
        ESP_LOGW(TAG, "Ops Command rejected: invalid len=%u", (unsigned)om_len);
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }

    char buf[BLE_GW_OPS_CMD_MAX_LEN + 1U];
    uint16_t copied = 0;
    int rc = ble_hs_mbuf_to_flat(ctxt->om, buf, BLE_GW_OPS_CMD_MAX_LEN, &copied);
    if (rc != 0 || copied != om_len) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    buf[copied] = '\0';

    return ble_gw_on_ops_write(conn_handle, buf, copied);
}

static int gatt_chr_access_ops_ack(uint16_t conn_handle,
                                   uint16_t attr_handle,
                                   struct ble_gatt_access_ctxt *ctxt,
                                   void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)ctxt;
    (void)arg;
    /* Notify-only characteristic */
    return BLE_ATT_ERR_READ_NOT_PERMITTED;
}

static int gatt_chr_access_ops_result(uint16_t conn_handle,
                                      uint16_t attr_handle,
                                      struct ble_gatt_access_ctxt *ctxt,
                                      void *arg)
{
    (void)attr_handle;
    (void)arg;

    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }

    char buf[BLE_GW_OPS_RESULT_MAX_LEN + 1U];
    size_t len = 0;
    int rc = ble_gw_read_ops_result(conn_handle, buf, sizeof(buf), &len);
    if (rc != 0) {
        return rc;
    }

    if (len == 0U) {
        return 0;
    }
    int om_rc = os_mbuf_append(ctxt->om, buf, (uint16_t)len);
    return (om_rc == 0) ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static const struct ble_gatt_svc_def s_gatt_svcs[] = {
    {
        /* Provisioning Service */
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &s_uuid_prov_svc.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = &s_uuid_prov_write.u,
                .access_cb = gatt_chr_access_prov_write,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC | BLE_GATT_CHR_F_WRITE_AUTHEN,
            },
            {
                .uuid = &s_uuid_prov_status.u,
                .access_cb = gatt_chr_access_prov_status,
                .val_handle = &g_ble_gw_prov_status_val_handle,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC | BLE_GATT_CHR_F_READ_AUTHEN |
                         BLE_GATT_CHR_F_NOTIFY,
            },
            { 0 },
        },
    },
    {
        /* Telemetry & Ops Service */
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &s_uuid_ops_svc.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = &s_uuid_dev_status.u,
                .access_cb = gatt_chr_access_dev_status,
                .val_handle = &g_ble_gw_dev_status_val_handle,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC | BLE_GATT_CHR_F_READ_AUTHEN |
                         BLE_GATT_CHR_F_NOTIFY,
            },
            {
                .uuid = &s_uuid_ops_cmd.u,
                .access_cb = gatt_chr_access_ops_cmd,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC | BLE_GATT_CHR_F_WRITE_AUTHEN,
            },
            {
                .uuid = &s_uuid_ops_ack.u,
                .access_cb = gatt_chr_access_ops_ack,
                .val_handle = &g_ble_gw_ops_ack_val_handle,
                .flags = BLE_GATT_CHR_F_NOTIFY,
            },
            {
                .uuid = &s_uuid_ops_result.u,
                .access_cb = gatt_chr_access_ops_result,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC | BLE_GATT_CHR_F_READ_AUTHEN,
            },
            { 0 },
        },
    },
    { 0 },
};

int ble_gw_gatt_svr_init(void)
{
    ble_svc_gap_init();
    ble_svc_gatt_init();

    int rc = ble_gatts_count_cfg(s_gatt_svcs);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gatts_count_cfg failed: rc=%d", rc);
        return rc;
    }

    rc = ble_gatts_add_svcs(s_gatt_svcs);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gatts_add_svcs failed: rc=%d", rc);
        return rc;
    }

    return 0;
}

#endif /* CONFIG_GATEWAY_BLE_ENABLE */
