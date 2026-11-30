#include "ota_manager.h"

#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_https_ota.h"
#include "esp_system.h"
#include "nvs.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

static const char *TAG = "ota";

/* ── NVS keys ──────────────────────────────────────────────────── */
#define OTA_NVS_NS          "ota_config"
#define OTA_NVS_KEY_TOKEN   "gh_token"
#define OTA_NVS_KEY_OWNER   "gh_owner"
#define OTA_NVS_KEY_REPO    "gh_repo"

/* 默认 owner/repo，release.yml 里的仓库 */
#ifndef MIMI_GITHUB_OWNER
#define MIMI_GITHUB_OWNER   "memovai"
#endif
#ifndef MIMI_GITHUB_REPO
#define MIMI_GITHUB_REPO    "mimiclaw"
#endif

/* ── 当前运行分区版本号（编译时注入） ────────────────────────── */
#ifndef MIMI_FW_VERSION
#define MIMI_FW_VERSION     "0.1.0"
#endif

/* ==================================================================
 * 基础工具：URL HTTPS GET、版本号比较
 * ================================================================== */

typedef struct {
    char *body;
    int  code;
    bool ok;
} http_get_result_t;

static http_get_result_t http_get_json(const char *url, const char *token)
{
    http_get_result_t r = {0};
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 15000,
        .buffer_size = 4096,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    esp_http_client_set_header(client, "User-Agent", "mimiclaw-ota");
    esp_http_client_set_header(client, "Accept", "application/vnd.github+json");
    if (token && token[0]) {
        char auth[256];
        snprintf(auth, sizeof(auth), "Bearer %s", token);
        esp_http_client_set_header(client, "Authorization", auth);
    }

    r.code = esp_http_client_open(client, 0);
    if (r.code != 200) {
        ESP_LOGW(TAG, "http_open failed: %d", r.code);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return r;
    }

    int content_len = esp_http_client_fetch_headers(client);
    if (content_len <= 0) content_len = 8192;
    if (content_len > 64 * 1024) content_len = 64 * 1024;  /* cap */

    r.body = malloc(content_len + 1);
    if (!r.body) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        r.code = -2;
        return r;
    }

    int total = 0;
    while (total < content_len) {
        int n = esp_http_client_read(client, r.body + total, content_len - total);
        if (n <= 0) break;
        total += n;
    }
    r.body[total] = '\0';
    r.ok = true;
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return r;
}

/* 简易 JSON value 查找（不用 cJSON 依赖更轻） */
static const char *json_find(const char *json, const char *key)
{
    static char buf[128];
    snprintf(buf, sizeof(buf), "\"%s\":\"", key);
    const char *p = strstr(json, buf);
    if (!p) return NULL;
    p += strlen(buf);
    return p;  /* 调用方自己找到下一个 " */
}

static char *json_get_string(const char *json, const char *key, char *out, size_t out_size)
{
    const char *p = json_find(json, key);
    if (!p) { out[0] = '\0'; return out; }
    const char *q = strchr(p, '"');
    if (!q || q == p) { out[0] = '\0'; return out; }
    size_t n = (size_t)(q - p);
    if (n >= out_size) n = out_size - 1;
    memcpy(out, p, n);
    out[n] = '\0';
    return out;
}

/* v1.2.3 与 1.1.0 版本号比较 */
static bool version_newer(const char *tag, const char *cur)
{
    char t[32];
    strncpy(t, tag, sizeof(t) - 1);
    t[sizeof(t) - 1] = '\0';
    if (t[0] == 'v' || t[0] == 'V') memmove(t, t + 1, strlen(t));

    int a1 = 0, a2 = 0, a3 = 0, b1 = 0, b2 = 0, b3 = 0;
    sscanf(t, "%d.%d.%d", &a1, &a2, &a3);
    sscanf(cur, "%d.%d.%d", &b1, &b2, &b3);
    if (a1 != b1) return a1 > b1;
    if (a2 != b2) return a2 > b2;
    return a3 > b3;
}

/* ==================================================================
 * NVS config 读写
 * ================================================================== */

esp_err_t ota_read_gh_config(char *token, size_t token_len,
                              char *owner, size_t owner_len,
                              char *repo, size_t repo_len)
{
    nvs_handle_t h;
    if (token) token[0] = '\0';
    if (owner) snprintf(owner, owner_len, "%s", MIMI_GITHUB_OWNER);
    if (repo)  snprintf(repo, repo_len,  "%s", MIMI_GITHUB_REPO);

    if (nvs_open(OTA_NVS_NS, NVS_READONLY, &h) != ESP_OK) return ESP_OK;
    if (token) {
        size_t n = token_len;
        if (nvs_get_str(h, OTA_NVS_KEY_TOKEN, token, &n) != ESP_OK) token[0] = '\0';
    }
    if (owner) {
        size_t n = owner_len;
        if (nvs_get_str(h, OTA_NVS_KEY_OWNER, owner, &n) != ESP_OK)
            snprintf(owner, owner_len, "%s", MIMI_GITHUB_OWNER);
    }
    if (repo) {
        size_t n = repo_len;
        if (nvs_get_str(h, OTA_NVS_KEY_REPO, repo, &n) != ESP_OK)
            snprintf(repo, repo_len, "%s", MIMI_GITHUB_REPO);
    }
    nvs_close(h);
    return ESP_OK;
}

esp_err_t ota_save_gh_config(const char *token, const char *owner, const char *repo)
{
    nvs_handle_t h;
    ESP_ERROR_CHECK(nvs_open(OTA_NVS_NS, NVS_READWRITE, &h));
    if (token) {
        if (token[0]) nvs_set_str(h, OTA_NVS_KEY_TOKEN, token);
        else nvs_erase_key(h, OTA_NVS_KEY_TOKEN);
    }
    if (owner && owner[0]) nvs_set_str(h, OTA_NVS_KEY_OWNER, owner);
    if (repo  && repo[0])  nvs_set_str(h, OTA_NVS_KEY_REPO,  repo);
    nvs_commit(h);
    nvs_close(h);
    return ESP_OK;
}

/* ==================================================================
 * esp_https_ota 下载（直接 HTTPS 流式写入 OTA 分区）
 * ================================================================== */

esp_err_t ota_update_from_url(const char *url)
{
    ESP_LOGI(TAG, "Starting OTA from: %s", url);

    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 120000,
        .buffer_size = 8192,      /* S3 有 PSRAM，开大 buffer */
        .buffer_size_tx = 2048,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .follow_redirects = 1,
    };

    esp_https_ota_config_t ota_cfg = {
        .http_config = &cfg,
    };

    esp_err_t ret = esp_https_ota(&ota_cfg);
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "OTA successful, restarting...");
        vTaskDelay(pdMS_TO_TICKS(500));
        esp_restart();
    } else {
        ESP_LOGE(TAG, "OTA failed: %s", esp_err_to_name(ret));
    }
    return ret;
}

/* ==================================================================
 * GitHub Release 查询 + 自动 OTA
 * ================================================================== */

esp_err_t ota_check_and_update_from_github(bool manual, char *msg_out, size_t msg_len)
{
    if (!msg_out || msg_len == 0) return ESP_ERR_INVALID_ARG;

    char token[128] = {0}, owner[64] = {0}, repo[64] = {0};
    ota_read_gh_config(token, sizeof(token), owner, sizeof(owner), repo, sizeof(repo));

    char api_url[256];
    snprintf(api_url, sizeof(api_url),
             "https://api.github.com/repos/%s/%s/releases/latest", owner, repo);

    ESP_LOGI(TAG, "checking: %s", api_url);

    http_get_result_t r = http_get_json(api_url, token);
    if (!r.ok) {
        snprintf(msg_out, msg_len, "查询失败 HTTP %d", r.code);
        if (r.body) free(r.body);
        return ESP_FAIL;
    }

    char tag[64] = {0};
    json_get_string(r.body, "tag_name", tag, sizeof(tag));
    free(r.body);

    if (!tag[0]) {
        snprintf(msg_out, msg_len, "Release 中无 tag_name");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "latest=%s current=" MIMI_FW_VERSION, tag);

    if (!version_newer(tag, MIMI_FW_VERSION)) {
        snprintf(msg_out, msg_len, "已是最新 %s", tag);
        ESP_LOGI(TAG, "up to date");
        return ESP_ERR_NOT_FOUND;
    }

    /* 浏览器直链：release.yml 会产固定名 mimiclaw-ota.bin */
    char asset_url[512];
    snprintf(asset_url, sizeof(asset_url),
             "https://github.com/%s/%s/releases/download/%s/mimiclaw-ota.bin",
             owner, repo, tag);
    ESP_LOGI(TAG, "asset=%s", asset_url);

    snprintf(msg_out, msg_len, "正在下载 %s → 重启", tag);

    esp_err_t ret = ota_update_from_url(asset_url);
    if (ret != ESP_OK) {
        snprintf(msg_out, msg_len, "OTA 失败: %s", esp_err_to_name(ret));
    }
    return ret;
}
