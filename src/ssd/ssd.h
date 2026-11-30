#pragma once

#include <Arduino.h>

#include <cstdint>
#include <map>
#include <vector>

// MicroSD (TF) card SD_MMC pins for Waveshare ESP32-S3-Touch-AMOLED-1.8 (1-bit mode)
#define SD_CLK_PIN 2
#define SD_CMD_PIN 1
#define SD_D0_PIN 3

#define SSD_SETUP_FILE_PATH "/setup/setup.txt"

// Root handle constant matching MTP specification
constexpr uint32_t SSD_ROOT_HANDLE = 0xFFFFFFFFU;
constexpr uint32_t SSD_INVALID_HANDLE = 0x00000000U;

// MTP event codes emitted by the centralized storage actor
constexpr uint16_t SSD_MTP_EVENT_OBJECT_ADDED = 0x4002U;
constexpr uint16_t SSD_MTP_EVENT_OBJECT_REMOVED = 0x4003U;
constexpr uint16_t SSD_MTP_EVENT_OBJECT_INFO_CHANGED = 0x4007U;

struct SsdObjectInfo {
    uint32_t handle = SSD_INVALID_HANDLE;
    uint32_t parent_handle = SSD_ROOT_HANDLE;
    String path;
    String name;
    bool is_dir = false;
    uint64_t size = 0;
    time_t mtime = 0;
};

typedef void (*ssd_mtp_event_cb_t)(uint16_t event_code, uint32_t handle);

/**
 * @brief Register a callback invoked when ESP32-side mutations change files/folders.
 */
void ssd_set_mtp_event_callback(ssd_mtp_event_cb_t cb);

/**
 * @brief Start the centralized SSD actor task and mount the microSD card over SD_MMC (1-bit mode).
 * @return true if the SD card is mounted and ready, false otherwise.
 */
bool ssd_init();

/**
 * @brief Read key=value variables from a setup file on the SD card via the SSD actor.
 */
bool ssd_read_setup_variables(std::map<String, String>& variables, const char* path = SSD_SETUP_FILE_PATH);

/**
 * @brief Read a single variable by key from the setup file on the SD card via the SSD actor.
 */
String ssd_read_setup_variable(const char* key, const String& default_value = "", const char* path = SSD_SETUP_FILE_PATH);

/**
 * @brief Query total and free capacity of the mounted SD card.
 */
bool ssd_get_storage_info(uint64_t* total_bytes, uint64_t* free_bytes);

/**
 * @brief Look up metadata and assign/return an ObjectHandle for a path.
 */
bool ssd_stat_path(const char* path, SsdObjectInfo* info);

/**
 * @brief Look up metadata for an existing ObjectHandle.
 */
bool ssd_stat_handle(uint32_t handle, SsdObjectInfo* info);

/**
 * @brief List immediate children of a directory handle (lazily indexing them).
 */
bool ssd_list_dir_by_handle(uint32_t parent_handle, std::vector<SsdObjectInfo>& out_entries);

/**
 * @brief Read a byte range from a file identified by ObjectHandle.
 */
bool ssd_read_file_range(uint32_t handle, uint64_t offset, uint8_t* buf, size_t len, size_t* out_read);

/**
 * @brief Read a byte range from a file identified by path.
 */
bool ssd_read_file_path(const char* path, uint64_t offset, uint8_t* buf, size_t len, size_t* out_read);

/**
 * @brief Create a file or directory under parent_handle.
 */
bool ssd_create_object(uint32_t parent_handle, const char* name, bool is_dir, uint32_t* out_handle, bool notify_mtp = true);

/**
 * @brief Write a chunk to an existing file handle at offset.
 */
bool ssd_write_file_chunk(uint32_t handle, uint64_t offset, const uint8_t* buf, size_t len, bool truncate_first, bool notify_mtp = true);

/**
 * @brief Finalize a file write (refresh cached size/mtime and optionally emit MTP event).
 */
bool ssd_finish_write(uint32_t handle, bool notify_mtp = true);

/**
 * @brief Delete a file or directory (recursively if directory) by ObjectHandle.
 */
bool ssd_delete_object(uint32_t handle, bool notify_mtp = true);

/**
 * @brief Rename or move an object by ObjectHandle.
 */
bool ssd_rename_object(uint32_t handle, uint32_t new_parent_handle, const char* new_name, bool notify_mtp = true);
