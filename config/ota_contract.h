#pragma once
#include <stdint.h>

/* Exact equality is required for app OTA: both apps must read AND write the
 * same persistent data. Epoch changes require a full-flash/migration plan.
 * This compatibility contract is not a cryptographic signature. */
#define NOMADCAST_OTA_CONTRACT_MAGIC 0x4e434f54u
#define NOMADCAST_OTA_CONTRACT_VERSION 1u
#define NOMADCAST_OTA_BOARD 0x53335632u /* ESP32-S3 PCB V1.2 / V2 profile */
#define NOMADCAST_OTA_LAYOUT 1u       /* partitions_ota.csv */
#define NOMADCAST_OTA_STORAGE 2u      /* sqlite-v1, no legacy JSON migration */
typedef struct {
    uint32_t magic, version, board, layout, storage;
    uint8_t font_header[48];
} nomadcast_ota_contract_t;
