#include "settings.h"

#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "settings";
#define NAMESPACE "settings"

static SemaphoreHandle_t s_lock;
static settings_t s_current = {
    .periodic_enabled = true,
    .interval_s = 900,
    .duration_s = 7,
    .brightness = 3,
    .manual_enabled = true,
    .demo_enabled = false,
    .ap_password = SETTINGS_AP_PASSWORD_DEFAULT,
};

static uint32_t clamp(uint32_t v, uint32_t lo, uint32_t hi) {
    return v < lo ? lo : v > hi ? hi : v;
}

static void sanitize(settings_t *s) {
    s->interval_s = clamp(s->interval_s, 60, 3600);
    s->duration_s = clamp(s->duration_s, 1, 30);
    s->brightness = (uint8_t)clamp(s->brightness, 1, 5);
    s->ap_password[SETTINGS_AP_PASSWORD_MAX] = '\0';
    // WPA2 rejects shorter passwords, which would stop the configuration network from starting.
    if (strlen(s->ap_password) < SETTINGS_AP_PASSWORD_MIN) {
        strlcpy(s->ap_password, SETTINGS_AP_PASSWORD_DEFAULT, sizeof(s->ap_password));
    }
}

// Each value has its own key, so adding a setting later never invalidates the saved ones.
static void load(nvs_handle_t h, settings_t *s) {
    uint8_t b;
    if (nvs_get_u8(h, "periodic", &b) == ESP_OK)   s->periodic_enabled = b;
    if (nvs_get_u8(h, "manual", &b) == ESP_OK)     s->manual_enabled = b;
    if (nvs_get_u8(h, "demo", &b) == ESP_OK)       s->demo_enabled = b;
    if (nvs_get_u8(h, "brightness", &b) == ESP_OK) s->brightness = b;
    nvs_get_u32(h, "interval_s", &s->interval_s);
    nvs_get_u32(h, "duration_s", &s->duration_s);
    char pass[sizeof(s->ap_password)];
    size_t len = sizeof(pass);
    if (nvs_get_str(h, "ap_password", pass, &len) == ESP_OK) {
        strlcpy(s->ap_password, pass, sizeof(s->ap_password));
    }
}

static esp_err_t store(nvs_handle_t h, const settings_t *s) {
    esp_err_t err = nvs_set_u8(h, "periodic", s->periodic_enabled);
    if (err == ESP_OK) err = nvs_set_u8(h, "manual", s->manual_enabled);
    if (err == ESP_OK) err = nvs_set_u8(h, "demo", s->demo_enabled);
    if (err == ESP_OK) err = nvs_set_u8(h, "brightness", s->brightness);
    if (err == ESP_OK) err = nvs_set_u32(h, "interval_s", s->interval_s);
    if (err == ESP_OK) err = nvs_set_u32(h, "duration_s", s->duration_s);
    if (err == ESP_OK) err = nvs_set_str(h, "ap_password", s->ap_password);
    if (err == ESP_OK) err = nvs_commit(h);
    return err;
}

esp_err_t settings_init(void) {
    if (s_lock) {
        return ESP_OK;
    }
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "Settings storage unreadable (%s); erasing it", esp_err_to_name(err));
        err = nvs_flash_erase();
        if (err == ESP_OK) {
            err = nvs_flash_init();
        }
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS unavailable: %s. Using defaults", esp_err_to_name(err));
        return err;
    }

    nvs_handle_t h;
    err = nvs_open(NAMESPACE, NVS_READONLY, &h);
    if (err == ESP_OK) {
        load(h, &s_current);
        nvs_close(h);
        sanitize(&s_current);
    } else if (err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGE(TAG, "Cannot read settings: %s. Using defaults", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "Loaded: periodic=%d interval=%lus duration=%lus brightness=%u demo=%d",
             s_current.periodic_enabled, (unsigned long)s_current.interval_s,
             (unsigned long)s_current.duration_s, s_current.brightness, s_current.demo_enabled);
    return ESP_OK;
}

void settings_get(settings_t *out) {
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_current;
    if (s_lock) xSemaphoreGive(s_lock);
}

esp_err_t settings_save(const settings_t *in) {
    if (!in || !s_lock) {
        return in ? ESP_ERR_INVALID_STATE : ESP_ERR_INVALID_ARG;
    }
    settings_t next = *in;
    sanitize(&next);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    nvs_handle_t h;
    esp_err_t err = nvs_open(NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = store(h, &next);
        nvs_close(h);
    }
    if (err == ESP_OK) {
        s_current = next;
    }
    xSemaphoreGive(s_lock);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Settings not saved: %s", esp_err_to_name(err));
    }
    return err;
}
