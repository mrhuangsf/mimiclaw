#pragma once

#include "esp_err.h"
#include <stdbool.h>

#ifndef MIMI_FW_VERSION
#define MIMI_FW_VERSION "0.1.0"
#endif

/**
 * Perform OTA firmware update from a direct HTTPS URL.
 * Downloads the firmware binary and applies it. Reboots on success.
 *
 * @param url  HTTPS URL to the firmware .bin file
 * @return ESP_OK on success (device will reboot), error code otherwise
 */
esp_err_t ota_update_from_url(const char *url);

/**
 * Check GitHub Releases for a newer firmware and OTA if one is found.
 * Uses NVS-stored GitHub Token (optional for public repos) + owner/repo.
 *
 * @param manual   true = user-triggered (log verbosely), false = auto-timer
 * @param msg_out  char buffer (≥128 bytes) for human-readable status
 * @param msg_len  size of msg_out
 * @return ESP_OK if OTA initiated (will reboot), ESP_ERR_NOT_FOUND if up-to-date,
 *                other error on failure
 */
esp_err_t ota_check_and_update_from_github(bool manual, char *msg_out, size_t msg_len);

/**
 * Read NVS-stored GitHub OTA config (token/owner/repo).
 */
esp_err_t ota_read_gh_config(char *token, size_t token_len,
                              char *owner, size_t owner_len,
                              char *repo, size_t repo_len);

/**
 * Save GitHub OTA config to NVS. token="" clears.
 */
esp_err_t ota_save_gh_config(const char *token, const char *owner, const char *repo);
