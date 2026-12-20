/** @file ota_internal.h  Shared by the upload and GitHub update paths. */
#pragma once

#include <stdbool.h>
#include "esp_app_desc.h"

/** Only one update may run at a time. Returns false if one already is. */
bool ota_claim(void);
/** Finish without installing. error NULL clears the last error. */
void ota_release(const char *error);
/** True while the running image is still waiting to be confirmed. */
bool ota_is_confirming(void);
/** NULL if the image is MatrixFluid firmware, else the reason it is not. */
const char *ota_reject_app(const esp_app_desc_t *app);
/** Restart after the last HTTP reply has had time to leave. The claim stays held. */
void ota_restart_soon(void);
