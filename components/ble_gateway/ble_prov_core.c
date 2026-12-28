#include "ble_prov_core.h"
#include "cJSON.h"

#include <stdio.h>
#include <string.h>

const char *ble_prov_parse_err_to_str(ble_prov_parse_err_t err)
{
    switch (err) {
    case BLE_PROV_PARSE_OK:               return "OK";
    case BLE_PROV_PARSE_INVALID_JSON:     return "INVALID_JSON";
    case BLE_PROV_PARSE_INVALID_FIELD:    return "INVALID_FIELD";
    case BLE_PROV_PARSE_INVALID_SSID:     return "INVALID_SSID";
    case BLE_PROV_PARSE_INVALID_PASSWORD: return "INVALID_PASSWORD";
    case BLE_PROV_PARSE_INVALID_URI:      return "INVALID_URI";
    default:                              return "INVALID_FIELD";
    }
}

static bool is_hex_char(char c)
{
    return (c >= '0' && c <= '9') ||
           (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
}

static bool is_printable_ascii(unsigned char c)
{
    return c >= 0x20U && c <= 0x7EU;
}

bool ble_prov_validate_ssid(const char *ssid)
{
    if (!ssid) {
        return false;
    }
    size_t len = strlen(ssid);
    if (len == 0U || len > BLE_PROV_SSID_MAX_LEN) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)ssid[i];
        if (c < 0x20U || c == 0x7FU) {
            return false;
        }
    }
    return true;
}

bool ble_prov_validate_password(const char *pass)
{
    if (!pass) {
        return false;
    }
    size_t len = strlen(pass);
    if (len == 0U) {
        return true; /* Open network */
    }
    if (len == 64U) {
        for (size_t i = 0; i < len; i++) {
            if (!is_hex_char(pass[i])) {
                return false;
            }
        }
        return true; /* Raw 256-bit hex PSK */
    }
    if (len >= 8U && len <= 63U) {
        for (size_t i = 0; i < len; i++) {
            if (!is_printable_ascii((unsigned char)pass[i])) {
                return false;
            }
        }
        return true;
    }
    return false;
}

static bool validate_port_str(const char *p, size_t len)
{
    if (!p || len == 0U || len > 5U) {
        return false;
    }
    uint32_t port = 0U;
    for (size_t i = 0; i < len; i++) {
        if (p[i] < '0' || p[i] > '9') {
            return false;
        }
        port = port * 10U + (uint32_t)(p[i] - '0');
    }
    return port >= 1U && port <= 65535U;
}

bool ble_prov_validate_mqtt_uri(const char *uri, bool tls_only)
{
    if (!uri) {
        return false;
    }
    size_t len = strlen(uri);
    if (len == 0U || len > BLE_PROV_URI_MAX_LEN) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)uri[i];
        if (c <= 0x20U || c >= 0x7FU) {
            return false;
        }
    }

    size_t scheme_len = 0U;
    bool is_tls = false;
    if (strncmp(uri, "mqtts://", 8) == 0) {
        scheme_len = 8U;
        is_tls = true;
    } else if (strncmp(uri, "wss://", 6) == 0) {
        scheme_len = 6U;
        is_tls = true;
    } else if (strncmp(uri, "mqtt://", 7) == 0) {
        scheme_len = 7U;
        is_tls = false;
    } else if (strncmp(uri, "ws://", 5) == 0) {
        scheme_len = 5U;
        is_tls = false;
    } else {
        return false;
    }

    if (tls_only && !is_tls) {
        return false;
    }

    const char *authority = uri + scheme_len;
    const char *slash = strchr(authority, '/');
    size_t auth_len = slash ? (size_t)(slash - authority) : strlen(authority);
    if (auth_len == 0U) {
        return false;
    }
    if (memchr(authority, '@', auth_len) != NULL) {
        return false; /* Userinfo not supported in v1.4 */
    }

    if (authority[0] == '[') {
        const char *close_br = (const char *)memchr(authority, ']', auth_len);
        if (!close_br || close_br == authority + 1) {
            return false;
        }
        size_t host_part_len = (size_t)(close_br - authority) + 1U;
        if (host_part_len < auth_len) {
            if (authority[host_part_len] != ':') {
                return false;
            }
            return validate_port_str(authority + host_part_len + 1U,
                                     auth_len - host_part_len - 1U);
        }
        return true;
    }

    const char *colon = (const char *)memchr(authority, ':', auth_len);
    if (colon) {
        size_t host_len = (size_t)(colon - authority);
        if (host_len == 0U) {
            return false;
        }
        /* Reject a second colon in non-bracketed authority */
        if (memchr(colon + 1, ':', auth_len - host_len - 1U) != NULL) {
            return false;
        }
        return validate_port_str(colon + 1, auth_len - host_len - 1U);
    }

    return true;
}

static bool validate_client_id(const char *cid)
{
    if (!cid) {
        return false;
    }
    size_t len = strlen(cid);
    if (len > BLE_PROV_CLIENT_ID_MAX_LEN) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)cid[i];
        if (c <= 0x20U || c >= 0x7FU) {
            return false;
        }
    }
    return true;
}

static bool validate_mqtt_cred(const char *str, size_t max_len)
{
    if (!str) {
        return false;
    }
    size_t len = strlen(str);
    if (len > max_len) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)str[i];
        if (c < 0x20U || c == 0x7FU) {
            return false;
        }
    }
    return true;
}

static bool json_has_duplicate_keys(const cJSON *node)
{
    if (!node) {
        return false;
    }
    if (cJSON_IsObject(node)) {
        for (const cJSON *a = node->child; a != NULL; a = a->next) {
            if (a->string) {
                for (const cJSON *b = a->next; b != NULL; b = b->next) {
                    if (b->string && strcmp(a->string, b->string) == 0) {
                        return true;
                    }
                }
            }
            if (json_has_duplicate_keys(a)) {
                return true;
            }
        }
    } else if (cJSON_IsArray(node)) {
        for (const cJSON *el = node->child; el != NULL; el = el->next) {
            if (json_has_duplicate_keys(el)) {
                return true;
            }
        }
    }
    return false;
}

static bool is_json_ws(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

ble_prov_parse_err_t ble_prov_parse_json(const char *json, size_t len,
                                         bool tls_only,
                                         ble_prov_req_t *out_req)
{
    if (!out_req) {
        return BLE_PROV_PARSE_INVALID_FIELD;
    }
    memset(out_req, 0, sizeof(*out_req));

    if (!json || len == 0U || len > BLE_PROV_MAX_JSON_LEN) {
        return BLE_PROV_PARSE_INVALID_JSON;
    }
    /* Reject embedded NUL bytes */
    if (memchr(json, '\0', len) != NULL) {
        return BLE_PROV_PARSE_INVALID_JSON;
    }

    const char *parse_end = NULL;
    cJSON *root = cJSON_ParseWithLengthOpts(json, len, &parse_end, false);
    if (!root || !parse_end) {
        if (root) {
            cJSON_Delete(root);
        }
        return BLE_PROV_PARSE_INVALID_JSON;
    }

    /* Ensure only whitespace follows the root JSON value */
    while (parse_end < json + len) {
        if (!is_json_ws(*parse_end)) {
            cJSON_Delete(root);
            return BLE_PROV_PARSE_INVALID_JSON;
        }
        parse_end++;
    }

    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return BLE_PROV_PARSE_INVALID_FIELD;
    }
    if (json_has_duplicate_keys(root)) {
        cJSON_Delete(root);
        return BLE_PROV_PARSE_INVALID_FIELD;
    }

    ble_prov_parse_err_t res = BLE_PROV_PARSE_OK;
    for (const cJSON *item = root->child; item != NULL; item = item->next) {
        if (!item->string) {
            res = BLE_PROV_PARSE_INVALID_FIELD;
            break;
        }

        if (strcmp(item->string, "force_save") == 0) {
            if (!cJSON_IsBool(item)) {
                res = BLE_PROV_PARSE_INVALID_FIELD;
                break;
            }
            out_req->force_save = cJSON_IsTrue(item);
        } else if (strcmp(item->string, "wifi") == 0) {
            if (!cJSON_IsObject(item)) {
                res = BLE_PROV_PARSE_INVALID_FIELD;
                break;
            }
            bool saw_ssid = false;
            for (const cJSON *wf = item->child; wf != NULL; wf = wf->next) {
                if (!wf->string) {
                    res = BLE_PROV_PARSE_INVALID_FIELD;
                    break;
                }
                if (strcmp(wf->string, "ssid") == 0) {
                    if (!cJSON_IsString(wf) || !wf->valuestring) {
                        res = BLE_PROV_PARSE_INVALID_SSID;
                        break;
                    }
                    if (!ble_prov_validate_ssid(wf->valuestring)) {
                        res = BLE_PROV_PARSE_INVALID_SSID;
                        break;
                    }
                    size_t slen = strlen(wf->valuestring);
                    memcpy(out_req->ssid, wf->valuestring, slen);
                    out_req->ssid[slen] = '\0';
                    saw_ssid = true;
                } else if (strcmp(wf->string, "pass") == 0) {
                    if (!cJSON_IsString(wf) || !wf->valuestring) {
                        res = BLE_PROV_PARSE_INVALID_PASSWORD;
                        break;
                    }
                    if (!ble_prov_validate_password(wf->valuestring)) {
                        res = BLE_PROV_PARSE_INVALID_PASSWORD;
                        break;
                    }
                    size_t plen = strlen(wf->valuestring);
                    memcpy(out_req->pass, wf->valuestring, plen);
                    out_req->pass[plen] = '\0';
                } else {
                    res = BLE_PROV_PARSE_INVALID_FIELD;
                    break;
                }
            }
            if (res != BLE_PROV_PARSE_OK) {
                break;
            }
            if (!saw_ssid) {
                res = BLE_PROV_PARSE_INVALID_SSID;
                break;
            }
            out_req->has_wifi = true;
        } else if (strcmp(item->string, "mqtt") == 0) {
            if (!cJSON_IsObject(item)) {
                res = BLE_PROV_PARSE_INVALID_FIELD;
                break;
            }
            bool saw_uri = false;
            for (const cJSON *mf = item->child; mf != NULL; mf = mf->next) {
                if (!mf->string) {
                    res = BLE_PROV_PARSE_INVALID_FIELD;
                    break;
                }
                if (strcmp(mf->string, "uri") == 0) {
                    if (!cJSON_IsString(mf) || !mf->valuestring) {
                        res = BLE_PROV_PARSE_INVALID_URI;
                        break;
                    }
                    if (!ble_prov_validate_mqtt_uri(mf->valuestring, tls_only)) {
                        res = BLE_PROV_PARSE_INVALID_URI;
                        break;
                    }
                    size_t ulen = strlen(mf->valuestring);
                    memcpy(out_req->mqtt_uri, mf->valuestring, ulen);
                    out_req->mqtt_uri[ulen] = '\0';
                    saw_uri = true;
                } else if (strcmp(mf->string, "client_id") == 0) {
                    if (!cJSON_IsString(mf) || !mf->valuestring ||
                        !validate_client_id(mf->valuestring)) {
                        res = BLE_PROV_PARSE_INVALID_FIELD;
                        break;
                    }
                    size_t clen = strlen(mf->valuestring);
                    memcpy(out_req->mqtt_client_id, mf->valuestring, clen);
                    out_req->mqtt_client_id[clen] = '\0';
                } else if (strcmp(mf->string, "username") == 0) {
                    if (!cJSON_IsString(mf) || !mf->valuestring ||
                        !validate_mqtt_cred(mf->valuestring, BLE_PROV_MQTT_USER_MAX_LEN)) {
                        res = BLE_PROV_PARSE_INVALID_FIELD;
                        break;
                    }
                    size_t ulen = strlen(mf->valuestring);
                    memcpy(out_req->mqtt_username, mf->valuestring, ulen);
                    out_req->mqtt_username[ulen] = '\0';
                    out_req->has_mqtt_username = true;
                } else if (strcmp(mf->string, "password") == 0) {
                    if (!cJSON_IsString(mf) || !mf->valuestring ||
                        !validate_mqtt_cred(mf->valuestring, BLE_PROV_MQTT_PASS_MAX_LEN)) {
                        res = BLE_PROV_PARSE_INVALID_FIELD;
                        break;
                    }
                    size_t plen = strlen(mf->valuestring);
                    memcpy(out_req->mqtt_password, mf->valuestring, plen);
                    out_req->mqtt_password[plen] = '\0';
                    out_req->has_mqtt_password = true;
                } else {
                    res = BLE_PROV_PARSE_INVALID_FIELD;
                    break;
                }
            }
            if (res != BLE_PROV_PARSE_OK) {
                break;
            }
            if (!saw_uri) {
                res = BLE_PROV_PARSE_INVALID_URI;
                break;
            }
            out_req->has_mqtt = true;
        } else {
            res = BLE_PROV_PARSE_INVALID_FIELD;
            break;
        }
    }

    cJSON_Delete(root);

    if (res == BLE_PROV_PARSE_OK && !out_req->has_wifi && !out_req->has_mqtt) {
        res = BLE_PROV_PARSE_INVALID_FIELD;
    }
    if (res != BLE_PROV_PARSE_OK) {
        memset(out_req, 0, sizeof(*out_req));
    }
    return res;
}

uint16_t ble_prov_eff_mtu(uint16_t att_mtu)
{
    return (att_mtu > 3U) ? (uint16_t)(att_mtu - 3U) : 0U;
}

bool ble_prov_format_status_notify(const ble_status_snapshot_t *snap,
                                   uint16_t att_mtu,
                                   char *out_buf, size_t out_cap,
                                   size_t *out_len,
                                   bool *out_degraded)
{
    if (!snap || !out_buf || out_cap == 0U || !out_len) {
        return false;
    }
    *out_len = 0U;
    if (out_degraded) {
        *out_degraded = false;
    }

    uint16_t eff_mtu = ble_prov_eff_mtu(att_mtu);
    if (eff_mtu == 0U) {
        return false;
    }

    const char *ota_str = (snap->ota_state[0] != '\0') ? snap->ota_state : "unknown";
    char full_buf[BLE_NOTIFY_MAX_PAYLOAD + 1U];
    int n_full = snprintf(
        full_buf, sizeof(full_buf),
        "{\"w\":%u,\"m\":%u,\"t\":%.1f,\"h\":%.1f,\"l\":%lu,\"r\":%u,\"q\":%u,\"cp\":%lu,\"ih\":%lu,\"ota\":\"%.15s\"}",
        snap->wifi_connected ? 1U : 0U,
        snap->mqtt_connected ? 1U : 0U,
        (double)snap->temperature,
        (double)snap->humidity,
        (unsigned long)snap->light_lux,
        snap->relay_state ? 1U : 0U,
        (unsigned)snap->quality_mask,
        (unsigned long)snap->cache_pending,
        (unsigned long)snap->internal_free_heap,
        ota_str);

    if (n_full > 0 &&
        (size_t)n_full < sizeof(full_buf) &&
        (size_t)n_full <= BLE_NOTIFY_MAX_PAYLOAD &&
        (size_t)n_full <= (size_t)eff_mtu &&
        (size_t)n_full < out_cap) {
        memcpy(out_buf, full_buf, (size_t)n_full + 1U);
        *out_len = (size_t)n_full;
        if (out_degraded) {
            *out_degraded = false;
        }
        return true;
    }

    /* Low-MTU fallback (e.g. ATT MTU 23B -> eff_mtu 20B): 19-byte valid JSON, never silently truncated */
    char compact_buf[32];
    int n_compact = snprintf(
        compact_buf, sizeof(compact_buf),
        "{\"w\":%u,\"m\":%u,\"r\":%u}",
        snap->wifi_connected ? 1U : 0U,
        snap->mqtt_connected ? 1U : 0U,
        snap->relay_state ? 1U : 0U);
    if (n_compact <= 0 ||
        (size_t)n_compact >= sizeof(compact_buf) ||
        (size_t)n_compact > (size_t)eff_mtu ||
        (size_t)n_compact >= out_cap) {
        return false;
    }

    memcpy(out_buf, compact_buf, (size_t)n_compact + 1U);
    *out_len = (size_t)n_compact;
    if (out_degraded) {
        *out_degraded = true;
    }
    return true;
}

void ble_notify_sched_init(ble_notify_sched_t *sched, uint32_t min_interval_ms)
{
    if (!sched) {
        return;
    }
    memset(sched, 0, sizeof(*sched));
    sched->min_interval_ms = min_interval_ms;
}

bool ble_notify_sched_push_periodic(ble_notify_sched_t *sched, const void *data, size_t len)
{
    if (!sched || !data || len == 0U || len > BLE_NOTIFY_MAX_PAYLOAD) {
        return false;
    }
    if (sched->periodic_pending) {
        sched->periodic_coalesced++;
    }
    memcpy(sched->periodic_slot.data, data, len);
    sched->periodic_slot.len = len;
    sched->periodic_pending  = true;
    return true;
}

bool ble_notify_sched_push_critical(ble_notify_sched_t *sched, const void *data, size_t len)
{
    if (!sched || !data || len == 0U || len > BLE_NOTIFY_MAX_PAYLOAD) {
        return false;
    }
    if (sched->crit_count >= BLE_NOTIFY_CRIT_QUEUE_CAP) {
        sched->critical_dropped++;
        return false;
    }
    ble_notify_item_t *slot = &sched->crit_ring[sched->crit_tail];
    memcpy(slot->data, data, len);
    slot->len = len;
    sched->crit_tail = (uint8_t)((sched->crit_tail + 1U) % BLE_NOTIFY_CRIT_QUEUE_CAP);
    sched->crit_count++;
    return true;
}

bool ble_notify_sched_pop(ble_notify_sched_t *sched, uint64_t now_ms,
                          void *out_buf, size_t out_cap,
                          size_t *out_len, bool *out_is_critical)
{
    if (!sched || !out_buf || !out_len) {
        return false;
    }
    *out_len = 0U;
    if (out_is_critical) {
        *out_is_critical = false;
    }

    if (sched->crit_count > 0U) {
        const ble_notify_item_t *slot = &sched->crit_ring[sched->crit_head];
        if (slot->len > out_cap) {
            return false;
        }
        memcpy(out_buf, slot->data, slot->len);
        *out_len = slot->len;
        sched->crit_head = (uint8_t)((sched->crit_head + 1U) % BLE_NOTIFY_CRIT_QUEUE_CAP);
        sched->crit_count--;
        if (out_is_critical) {
            *out_is_critical = true;
        }
        return true;
    }

    if (!sched->periodic_pending) {
        return false;
    }
    if (sched->has_sent_periodic &&
        sched->min_interval_ms > 0U &&
        (now_ms < sched->last_periodic_sent_ms ||
         (now_ms - sched->last_periodic_sent_ms) < (uint64_t)sched->min_interval_ms)) {
        return false;
    }
    if (sched->periodic_slot.len > out_cap) {
        return false;
    }

    memcpy(out_buf, sched->periodic_slot.data, sched->periodic_slot.len);
    *out_len = sched->periodic_slot.len;
    sched->periodic_pending      = false;
    sched->has_sent_periodic     = true;
    sched->last_periodic_sent_ms = now_ms;
    if (out_is_critical) {
        *out_is_critical = false;
    }
    return true;
}
