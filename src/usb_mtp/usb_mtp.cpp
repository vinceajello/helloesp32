#include "usb_mtp.h"

#include "soc/soc_caps.h"
#if SOC_USB_OTG_SUPPORTED

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstring>
#include <vector>

#include "device/usbd_pvt.h"
#include "esp32-hal-tinyusb.h"
#include "ssd/ssd.h"
#include "tusb.h"

namespace {

// USB Still Image / PTP / MTP Class
constexpr uint8_t MTP_ITF_CLASS = 0x06;
constexpr uint8_t MTP_ITF_SUBCLASS = 0x01;
constexpr uint8_t MTP_ITF_PROTOCOL = 0x01;
constexpr uint16_t MTP_EP_SIZE = 64;

// MTP Container Types
constexpr uint16_t MTP_CONTAINER_COMMAND = 1;
constexpr uint16_t MTP_CONTAINER_DATA = 2;
constexpr uint16_t MTP_CONTAINER_RESPONSE = 3;
constexpr uint16_t MTP_CONTAINER_EVENT = 4;

// MTP Operation Codes
constexpr uint16_t MTP_OP_GET_DEVICE_INFO = 0x1001;
constexpr uint16_t MTP_OP_OPEN_SESSION = 0x1002;
constexpr uint16_t MTP_OP_CLOSE_SESSION = 0x1003;
constexpr uint16_t MTP_OP_GET_STORAGE_IDS = 0x1004;
constexpr uint16_t MTP_OP_GET_STORAGE_INFO = 0x1005;
constexpr uint16_t MTP_OP_GET_NUM_OBJECTS = 0x1006;
constexpr uint16_t MTP_OP_GET_OBJECT_HANDLES = 0x1007;
constexpr uint16_t MTP_OP_GET_OBJECT_INFO = 0x1008;
constexpr uint16_t MTP_OP_GET_OBJECT = 0x1009;
constexpr uint16_t MTP_OP_DELETE_OBJECT = 0x100B;
constexpr uint16_t MTP_OP_SEND_OBJECT_INFO = 0x100C;
constexpr uint16_t MTP_OP_SEND_OBJECT = 0x100D;
constexpr uint16_t MTP_OP_GET_DEVICE_PROP_DESC = 0x1014;
constexpr uint16_t MTP_OP_GET_DEVICE_PROP_VALUE = 0x1015;
constexpr uint16_t MTP_OP_GET_PARTIAL_OBJECT = 0x101B;
constexpr uint16_t MTP_OP_GET_OBJECT_PROPS_SUPPORTED = 0x9801;
constexpr uint16_t MTP_OP_GET_OBJECT_PROP_DESC = 0x9802;
constexpr uint16_t MTP_OP_GET_OBJECT_PROP_VALUE = 0x9803;
constexpr uint16_t MTP_OP_SET_OBJECT_PROP_VALUE = 0x9804;
constexpr uint16_t MTP_OP_GET_OBJECT_PROP_LIST = 0x9805;
constexpr uint16_t MTP_OP_SEND_OBJECT_PROP_LIST = 0x9808;

// MTP Response Codes
constexpr uint16_t MTP_RESP_OK = 0x2001;
constexpr uint16_t MTP_RESP_GENERAL_ERROR = 0x2002;
constexpr uint16_t MTP_RESP_SESSION_NOT_OPEN = 0x2003;
constexpr uint16_t MTP_RESP_INVALID_TRANSACTION_ID = 0x2004;
constexpr uint16_t MTP_RESP_OPERATION_NOT_SUPPORTED = 0x2005;
constexpr uint16_t MTP_RESP_PARAMETER_NOT_SUPPORTED = 0x2006;
constexpr uint16_t MTP_RESP_INVALID_STORAGE_ID = 0x2008;
constexpr uint16_t MTP_RESP_INVALID_OBJECT_HANDLE = 0x2009;
constexpr uint16_t MTP_RESP_DEVICE_PROP_NOT_SUPPORTED = 0x200A;
constexpr uint16_t MTP_RESP_STORE_FULL = 0x200C;
constexpr uint16_t MTP_RESP_ACCESS_DENIED = 0x200F;
constexpr uint16_t MTP_RESP_SESSION_ALREADY_OPEN = 0x201E;
constexpr uint16_t MTP_RESP_INVALID_PARENT_OBJECT = 0x201A;
constexpr uint16_t MTP_RESP_OBJECT_PROP_NOT_SUPPORTED = 0xA80A;

// MTP Formats & Properties
constexpr uint16_t MTP_FMT_UNDEFINED = 0x3000;
constexpr uint16_t MTP_FMT_ASSOCIATION = 0x3001;
constexpr uint16_t MTP_FMT_TEXT = 0x3004;
constexpr uint16_t MTP_PROP_DEVICE_FRIENDLY_NAME = 0xD402;
constexpr uint16_t MTP_OBJ_PROP_STORAGE_ID = 0xDC01;
constexpr uint16_t MTP_OBJ_PROP_OBJECT_FORMAT = 0xDC02;
constexpr uint16_t MTP_OBJ_PROP_PROTECTION_STATUS = 0xDC03;
constexpr uint16_t MTP_OBJ_PROP_OBJECT_SIZE = 0xDC04;
constexpr uint16_t MTP_OBJ_PROP_OBJECT_FILE_NAME = 0xDC07;
constexpr uint16_t MTP_OBJ_PROP_PARENT_OBJECT = 0xDC0B;
constexpr uint16_t MTP_OBJ_PROP_PERSISTENT_UID = 0xDC41;
constexpr uint16_t MTP_OBJ_PROP_NAME = 0xDC44;

constexpr uint32_t MTP_STORAGE_ID = 0x00010001U;
constexpr size_t MTP_XFER_CHUNK_SIZE = 4096;

struct __attribute__((packed)) MtpContainerHeader {
    uint32_t length;
    uint16_t type;
    uint16_t code;
    uint32_t transaction_id;
};

struct __attribute__((packed)) MtpCommandContainer {
    MtpContainerHeader hdr;
    uint32_t params[5];
};

// TinyUSB endpoint & driver state
static uint8_t s_rhport = 0;
static uint8_t s_itf_num = 0;
static uint8_t s_ep_out = 0;
static uint8_t s_ep_in = 0;
static uint8_t s_ep_evt = 0;
static volatile bool s_mounted = false;

static uint8_t s_rx_pkt[MTP_EP_SIZE] __attribute__((aligned(4)));
static volatile uint32_t s_rx_pkt_len = 0;
static volatile bool s_rx_armed = false;

static SemaphoreHandle_t s_rx_sem = nullptr;
static SemaphoreHandle_t s_tx_sem = nullptr;
static SemaphoreHandle_t s_evt_sem = nullptr;
static TaskHandle_t s_worker_task = nullptr;

static volatile bool s_session_open = false;
static uint32_t s_session_id = 0;
static volatile bool s_busy = false;

// Pending SendObjectInfo -> SendObject state
static bool s_has_pending_send = false;
static uint32_t s_pending_parent = SSD_ROOT_HANDLE;
static String s_pending_name;
static uint64_t s_pending_size = 0;

static void arm_rx_deferred(void* param) {
    (void)param;
    if (s_mounted && s_ep_out != 0 && !s_rx_armed) {
        s_rx_armed = true;
        usbd_edpt_xfer(s_rhport, s_ep_out, s_rx_pkt, MTP_EP_SIZE, false);
    }
}

static void request_arm_rx() {
    usbd_defer_func(arm_rx_deferred, nullptr, false);
}

static bool usb_read_packet(uint8_t* dst, uint32_t* out_len) {
    if (xSemaphoreTake(s_rx_sem, portMAX_DELAY) != pdTRUE) {
        return false;
    }
    uint32_t n = s_rx_pkt_len;
    if (n > 0 && dst) {
        memcpy(dst, s_rx_pkt, n);
    }
    if (out_len) *out_len = n;
    request_arm_rx();
    return true;
}

static bool usb_send_raw(const uint8_t* data, size_t len) {
    if (!s_mounted || s_ep_in == 0) {
        return false;
    }
    size_t offset = 0;
    while (offset < len) {
        uint16_t chunk = static_cast<uint16_t>(std::min<size_t>(len - offset, 2048));
        if (!usbd_edpt_xfer(s_rhport, s_ep_in, const_cast<uint8_t*>(data + offset), chunk, false)) {
            return false;
        }
        if (xSemaphoreTake(s_tx_sem, pdMS_TO_TICKS(5000)) != pdTRUE) {
            return false;
        }
        offset += chunk;
    }
    // Send ZLP if exact multiple of MTP_EP_SIZE
    if (len > 0 && (len % MTP_EP_SIZE) == 0) {
        if (!usbd_edpt_xfer(s_rhport, s_ep_in, nullptr, 0, false)) {
            return false;
        }
        if (xSemaphoreTake(s_tx_sem, pdMS_TO_TICKS(5000)) != pdTRUE) {
            return false;
        }
    }
    return true;
}

// Streaming helper for large Bulk IN transfers (e.g., GetObject)
static bool usb_send_stream_header_and_zlp(uint32_t total_container_len, uint16_t code, uint32_t tx_id,
                                           std::function<bool(uint8_t* chunk_buf, size_t max_chunk, size_t* out_len)> next_chunk) {
    if (!s_mounted || s_ep_in == 0) {
        return false;
    }
    uint8_t* buf = static_cast<uint8_t*>(malloc(MTP_XFER_CHUNK_SIZE));
    if (!buf) {
        return false;
    }

    MtpContainerHeader hdr;
    hdr.length = total_container_len;
    hdr.type = MTP_CONTAINER_DATA;
    hdr.code = code;
    hdr.transaction_id = tx_id;
    memcpy(buf, &hdr, sizeof(hdr));

    size_t first_payload = 0;
    bool ok = next_chunk(buf + sizeof(hdr), MTP_XFER_CHUNK_SIZE - sizeof(hdr), &first_payload);
    size_t sent_total = 0;
    if (ok) {
        size_t first_len = sizeof(hdr) + first_payload;
        if (!usbd_edpt_xfer(s_rhport, s_ep_in, buf, static_cast<uint16_t>(first_len), false) ||
            xSemaphoreTake(s_tx_sem, pdMS_TO_TICKS(5000)) != pdTRUE) {
            ok = false;
        } else {
            sent_total += first_len;
        }
    }

    while (ok && sent_total < total_container_len) {
        size_t chunk_len = 0;
        if (!next_chunk(buf, MTP_XFER_CHUNK_SIZE, &chunk_len) || chunk_len == 0) {
            ok = false;
            break;
        }
        if (!usbd_edpt_xfer(s_rhport, s_ep_in, buf, static_cast<uint16_t>(chunk_len), false) ||
            xSemaphoreTake(s_tx_sem, pdMS_TO_TICKS(5000)) != pdTRUE) {
            ok = false;
            break;
        }
        sent_total += chunk_len;
    }

    free(buf);
    if (ok && (total_container_len % MTP_EP_SIZE) == 0) {
        if (!usbd_edpt_xfer(s_rhport, s_ep_in, nullptr, 0, false) ||
            xSemaphoreTake(s_tx_sem, pdMS_TO_TICKS(5000)) != pdTRUE) {
            ok = false;
        }
    }
    return ok;
}

static void send_response(uint16_t code, uint32_t tx_id, const uint32_t* params = nullptr, uint8_t param_count = 0) {
    uint8_t buf[sizeof(MtpContainerHeader) + 5 * 4];
    MtpContainerHeader hdr;
    hdr.length = sizeof(MtpContainerHeader) + param_count * 4;
    hdr.type = MTP_CONTAINER_RESPONSE;
    hdr.code = code;
    hdr.transaction_id = tx_id;
    memcpy(buf, &hdr, sizeof(hdr));
    if (param_count > 0 && params) {
        memcpy(buf + sizeof(hdr), params, param_count * 4);
    }
    usb_send_raw(buf, hdr.length);
}

static void send_data_container(uint16_t code, uint32_t tx_id, const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> pkt(sizeof(MtpContainerHeader) + payload.size());
    MtpContainerHeader hdr;
    hdr.length = static_cast<uint32_t>(pkt.size());
    hdr.type = MTP_CONTAINER_DATA;
    hdr.code = code;
    hdr.transaction_id = tx_id;
    memcpy(pkt.data(), &hdr, sizeof(hdr));
    if (!payload.empty()) {
        memcpy(pkt.data() + sizeof(hdr), payload.data(), payload.size());
    }
    usb_send_raw(pkt.data(), pkt.size());
}

// Binary serialization helpers (little-endian)
static void push_u8(std::vector<uint8_t>& v, uint8_t val) { v.push_back(val); }
static void push_u16(std::vector<uint8_t>& v, uint16_t val) {
    v.push_back(val & 0xFF);
    v.push_back((val >> 8) & 0xFF);
}
static void push_u32(std::vector<uint8_t>& v, uint32_t val) {
    v.push_back(val & 0xFF);
    v.push_back((val >> 8) & 0xFF);
    v.push_back((val >> 16) & 0xFF);
    v.push_back((val >> 24) & 0xFF);
}
static void push_u64(std::vector<uint8_t>& v, uint64_t val) {
    push_u32(v, static_cast<uint32_t>(val & 0xFFFFFFFFULL));
    push_u32(v, static_cast<uint32_t>(val >> 32));
}
static void push_mtp_string(std::vector<uint8_t>& v, const String& s) {
    if (s.length() == 0) {
        push_u8(v, 0);
        return;
    }
    uint8_t char_count = static_cast<uint8_t>(std::min<size_t>(s.length() + 1, 255));
    push_u8(v, char_count);
    for (uint8_t i = 0; i < char_count - 1; ++i) {
        push_u16(v, static_cast<uint8_t>(s.charAt(i)));
    }
    push_u16(v, 0);
}
static void push_u16_array(std::vector<uint8_t>& v, const std::vector<uint16_t>& arr) {
    push_u32(v, static_cast<uint32_t>(arr.size()));
    for (uint16_t item : arr) push_u16(v, item);
}
static void push_u32_array(std::vector<uint8_t>& v, const std::vector<uint32_t>& arr) {
    push_u32(v, static_cast<uint32_t>(arr.size()));
    for (uint32_t item : arr) push_u32(v, item);
}

static String read_mtp_string(const uint8_t* data, size_t len, size_t* offset) {
    if (*offset >= len) return "";
    uint8_t count = data[(*offset)++];
    if (count == 0) return "";
    String out;
    for (uint8_t i = 0; i < count && (*offset + 1) < len; ++i) {
        uint16_t ch = data[*offset] | (static_cast<uint16_t>(data[*offset + 1]) << 8);
        *offset += 2;
        if (ch != 0) {
            out += static_cast<char>(ch & 0xFF);
        }
    }
    return out;
}

static uint16_t guess_format(const SsdObjectInfo& info) {
    if (info.is_dir) return MTP_FMT_ASSOCIATION;
    String lower = info.name;
    lower.toLowerCase();
    if (lower.endsWith(".txt") || lower.endsWith(".log") || lower.endsWith(".json") || lower.endsWith(".csv")) {
        return MTP_FMT_TEXT;
    }
    return MTP_FMT_UNDEFINED;
}

static void handle_get_device_info(uint32_t tx_id) {
    std::vector<uint8_t> d;
    push_u16(d, 100);  // StandardVersion 1.00
    push_u32(d, 0x00000006);  // VendorExtensionID (Microsoft MTP)
    push_u16(d, 100);  // VendorExtensionVersion
    push_mtp_string(d, "microsoft.com: 1.0;");
    push_u16(d, 0);  // FunctionalMode

    push_u16_array(d, {
        MTP_OP_GET_DEVICE_INFO, MTP_OP_OPEN_SESSION, MTP_OP_CLOSE_SESSION,
        MTP_OP_GET_STORAGE_IDS, MTP_OP_GET_STORAGE_INFO, MTP_OP_GET_NUM_OBJECTS,
        MTP_OP_GET_OBJECT_HANDLES, MTP_OP_GET_OBJECT_INFO, MTP_OP_GET_OBJECT,
        MTP_OP_DELETE_OBJECT, MTP_OP_SEND_OBJECT_INFO, MTP_OP_SEND_OBJECT,
        MTP_OP_GET_DEVICE_PROP_DESC, MTP_OP_GET_DEVICE_PROP_VALUE,
        MTP_OP_GET_PARTIAL_OBJECT, MTP_OP_GET_OBJECT_PROPS_SUPPORTED,
        MTP_OP_GET_OBJECT_PROP_DESC, MTP_OP_GET_OBJECT_PROP_VALUE,
        MTP_OP_SET_OBJECT_PROP_VALUE, MTP_OP_GET_OBJECT_PROP_LIST,
        MTP_OP_SEND_OBJECT_PROP_LIST
    });
    push_u16_array(d, {SSD_MTP_EVENT_OBJECT_ADDED, SSD_MTP_EVENT_OBJECT_REMOVED, SSD_MTP_EVENT_OBJECT_INFO_CHANGED});
    push_u16_array(d, {MTP_PROP_DEVICE_FRIENDLY_NAME});
    push_u16_array(d, {MTP_FMT_UNDEFINED, MTP_FMT_ASSOCIATION, MTP_FMT_TEXT});
    push_u16_array(d, {MTP_FMT_UNDEFINED, MTP_FMT_ASSOCIATION, MTP_FMT_TEXT});
    push_mtp_string(d, "Espressif");
    push_mtp_string(d, "ESP32-S3 Touch AMOLED");
    push_mtp_string(d, "1.0.0");
    push_mtp_string(d, "00010001");

    send_data_container(MTP_OP_GET_DEVICE_INFO, tx_id, d);
    send_response(MTP_RESP_OK, tx_id);
}

static void handle_get_storage_info(uint32_t tx_id, uint32_t storage_id) {
    if (storage_id != MTP_STORAGE_ID) {
        send_response(MTP_RESP_INVALID_STORAGE_ID, tx_id);
        return;
    }
    uint64_t total = 0, free_b = 0;
    if (!ssd_get_storage_info(&total, &free_b)) {
        send_response(MTP_RESP_GENERAL_ERROR, tx_id);
        return;
    }
    std::vector<uint8_t> d;
    push_u16(d, 0x0004);  // Removable RAM (SD card)
    push_u16(d, 0x0002);  // Generic Hierarchical FS
    push_u16(d, 0x0000);  // AccessCapability: Read-Write
    push_u64(d, total);
    push_u64(d, free_b);
    push_u32(d, 0xFFFFFFFFU);  // FreeSpaceInObjects (unused)
    push_mtp_string(d, "SD Card");
    push_mtp_string(d, "SD01");

    send_data_container(MTP_OP_GET_STORAGE_INFO, tx_id, d);
    send_response(MTP_RESP_OK, tx_id);
}

static void handle_get_object_handles(uint32_t tx_id, uint32_t storage_id, uint32_t format, uint32_t parent) {
    if (storage_id != 0xFFFFFFFFU && storage_id != MTP_STORAGE_ID) {
        send_response(MTP_RESP_INVALID_STORAGE_ID, tx_id);
        return;
    }
    if (parent == 0) parent = SSD_ROOT_HANDLE;

    std::vector<SsdObjectInfo> entries;
    if (!ssd_list_dir_by_handle(parent, entries)) {
        send_response(MTP_RESP_INVALID_PARENT_OBJECT, tx_id);
        return;
    }

    std::vector<uint32_t> handles;
    handles.reserve(entries.size());
    for (const auto& e : entries) {
        if (format == 0 || format == 0xFFFFFFFFU || guess_format(e) == format) {
            handles.push_back(e.handle);
        }
    }

    std::vector<uint8_t> d;
    push_u32_array(d, handles);
    send_data_container(MTP_OP_GET_OBJECT_HANDLES, tx_id, d);
    send_response(MTP_RESP_OK, tx_id);
}

static void handle_get_object_info(uint32_t tx_id, uint32_t handle) {
    SsdObjectInfo info;
    if (!ssd_stat_handle(handle, &info)) {
        send_response(MTP_RESP_INVALID_OBJECT_HANDLE, tx_id);
        return;
    }
    std::vector<uint8_t> d;
    push_u32(d, MTP_STORAGE_ID);
    push_u16(d, guess_format(info));
    push_u16(d, 0x0000);  // ProtectionStatus: No protection
    push_u32(d, static_cast<uint32_t>(std::min<uint64_t>(info.size, 0xFFFFFFFFULL)));
    push_u16(d, 0);  // ThumbFormat
    push_u32(d, 0);  // ThumbCompressedSize
    push_u32(d, 0);  // ThumbPixWidth
    push_u32(d, 0);  // ThumbPixHeight
    push_u32(d, 0);  // ImagePixWidth
    push_u32(d, 0);  // ImagePixHeight
    push_u32(d, 0);  // ImageBitDepth
    push_u32(d, (info.parent_handle == SSD_ROOT_HANDLE) ? 0 : info.parent_handle);
    push_u16(d, info.is_dir ? 0x0001 : 0x0000);  // AssociationType (Generic Folder)
    push_u32(d, 0);  // AssociationDesc
    push_u32(d, 0);  // SequenceNumber
    push_mtp_string(d, info.name);
    push_mtp_string(d, "");  // DateCreated
    push_mtp_string(d, "");  // DateModified
    push_mtp_string(d, "");  // Keywords

    send_data_container(MTP_OP_GET_OBJECT_INFO, tx_id, d);
    send_response(MTP_RESP_OK, tx_id);
}

static void handle_get_object(uint32_t tx_id, uint32_t handle, uint64_t offset, uint64_t max_len, uint16_t op_code) {
    SsdObjectInfo info;
    if (!ssd_stat_handle(handle, &info) || info.is_dir) {
        send_response(MTP_RESP_INVALID_OBJECT_HANDLE, tx_id);
        return;
    }
    uint64_t remaining = (offset < info.size) ? std::min<uint64_t>(info.size - offset, max_len) : 0;
    uint64_t cursor = offset;
    uint32_t total_container_len = static_cast<uint32_t>(sizeof(MtpContainerHeader) + remaining);

    bool ok = usb_send_stream_header_and_zlp(
        total_container_len, op_code, tx_id,
        [&](uint8_t* buf, size_t cap, size_t* out_len) -> bool {
            size_t to_read = static_cast<size_t>(std::min<uint64_t>(cap, remaining));
            if (to_read == 0) {
                *out_len = 0;
                return true;
            }
            size_t got = 0;
            if (!ssd_read_file_range(handle, cursor, buf, to_read, &got)) {
                return false;
            }
            cursor += got;
            remaining -= got;
            *out_len = got;
            return true;
        });

    if (!ok) {
        send_response(MTP_RESP_GENERAL_ERROR, tx_id);
        return;
    }
    if (op_code == MTP_OP_GET_PARTIAL_OBJECT) {
        uint32_t actual = static_cast<uint32_t>(cursor - offset);
        send_response(MTP_RESP_OK, tx_id, &actual, 1);
    } else {
        send_response(MTP_RESP_OK, tx_id);
    }
}

static bool read_incoming_data_container(std::vector<uint8_t>& out_payload, uint32_t* out_tx_id) {
    uint8_t pkt[MTP_EP_SIZE];
    uint32_t len = 0;
    if (!usb_read_packet(pkt, &len) || len < sizeof(MtpContainerHeader)) {
        return false;
    }
    MtpContainerHeader hdr;
    memcpy(&hdr, pkt, sizeof(hdr));
    if (hdr.type != MTP_CONTAINER_DATA || hdr.length < sizeof(MtpContainerHeader)) {
        return false;
    }
    if (out_tx_id) *out_tx_id = hdr.transaction_id;

    uint32_t payload_total = hdr.length - sizeof(MtpContainerHeader);
    out_payload.resize(payload_total);
    uint32_t first_copy = std::min<uint32_t>(len - sizeof(MtpContainerHeader), payload_total);
    if (first_copy > 0) {
        memcpy(out_payload.data(), pkt + sizeof(MtpContainerHeader), first_copy);
    }
    uint32_t received = first_copy;
    while (received < payload_total) {
        if (!usb_read_packet(pkt, &len)) {
            return false;
        }
        uint32_t to_copy = std::min<uint32_t>(len, payload_total - received);
        if (to_copy > 0) {
            memcpy(out_payload.data() + received, pkt, to_copy);
            received += to_copy;
        }
    }
    return true;
}

static void handle_send_object_info(uint32_t tx_id, uint32_t storage_id, uint32_t parent) {
    std::vector<uint8_t> payload;
    if (!read_incoming_data_container(payload, nullptr)) {
        send_response(MTP_RESP_GENERAL_ERROR, tx_id);
        return;
    }
    if (storage_id != 0 && storage_id != 0xFFFFFFFFU && storage_id != MTP_STORAGE_ID) {
        send_response(MTP_RESP_INVALID_STORAGE_ID, tx_id);
        return;
    }
    if (parent == 0 || parent == 0xFFFFFFFFU) {
        parent = SSD_ROOT_HANDLE;
    }
    if (payload.size() < 52) {
        send_response(MTP_RESP_GENERAL_ERROR, tx_id);
        return;
    }

    uint16_t fmt = payload[4] | (static_cast<uint16_t>(payload[5]) << 8);
    uint32_t compressed_size = payload[8] | (static_cast<uint32_t>(payload[9]) << 8) |
                               (static_cast<uint32_t>(payload[10]) << 16) | (static_cast<uint32_t>(payload[11]) << 24);
    size_t str_off = 52;
    String filename = read_mtp_string(payload.data(), payload.size(), &str_off);
    if (filename.length() == 0) {
        send_response(MTP_RESP_GENERAL_ERROR, tx_id);
        return;
    }

    bool is_dir = (fmt == MTP_FMT_ASSOCIATION);
    if (is_dir) {
        uint32_t new_handle = SSD_INVALID_HANDLE;
        if (!ssd_create_object(parent, filename.c_str(), true, &new_handle, false)) {
            send_response(MTP_RESP_ACCESS_DENIED, tx_id);
            return;
        }
        s_has_pending_send = false;
        uint32_t params[3] = {MTP_STORAGE_ID, (parent == SSD_ROOT_HANDLE) ? 0 : parent, new_handle};
        send_response(MTP_RESP_OK, tx_id, params, 3);
        return;
    }

    // Create/truncate file immediately and stage handle for SendObject
    uint32_t new_handle = SSD_INVALID_HANDLE;
    if (!ssd_create_object(parent, filename.c_str(), false, &new_handle, false)) {
        send_response(MTP_RESP_ACCESS_DENIED, tx_id);
        return;
    }
    s_has_pending_send = true;
    s_pending_parent = new_handle;  // store created handle
    s_pending_name = filename;
    s_pending_size = compressed_size;

    uint32_t params[3] = {MTP_STORAGE_ID, (parent == SSD_ROOT_HANDLE) ? 0 : parent, new_handle};
    send_response(MTP_RESP_OK, tx_id, params, 3);
}

static void handle_send_object(uint32_t tx_id) {
    uint8_t pkt[MTP_EP_SIZE];
    uint32_t len = 0;
    if (!usb_read_packet(pkt, &len) || len < sizeof(MtpContainerHeader)) {
        send_response(MTP_RESP_GENERAL_ERROR, tx_id);
        return;
    }
    MtpContainerHeader hdr;
    memcpy(&hdr, pkt, sizeof(hdr));
    if (hdr.type != MTP_CONTAINER_DATA || hdr.length < sizeof(MtpContainerHeader)) {
        send_response(MTP_RESP_GENERAL_ERROR, tx_id);
        return;
    }
    if (!s_has_pending_send) {
        // Drain any remaining bytes? For now fail cleanly
        send_response(MTP_RESP_GENERAL_ERROR, tx_id);
        return;
    }

    uint32_t handle = s_pending_parent;
    s_has_pending_send = false;
    uint32_t payload_total = hdr.length - sizeof(MtpContainerHeader);

    uint8_t* chunk_buf = static_cast<uint8_t*>(malloc(MTP_XFER_CHUNK_SIZE));
    if (!chunk_buf) {
        send_response(MTP_RESP_STORE_FULL, tx_id);
        return;
    }

    size_t buf_used = 0;
    uint64_t write_offset = 0;
    bool first_write = true;
    bool write_ok = true;

    uint32_t first_copy = std::min<uint32_t>(len - sizeof(MtpContainerHeader), payload_total);
    if (first_copy > 0) {
        memcpy(chunk_buf, pkt + sizeof(MtpContainerHeader), first_copy);
        buf_used += first_copy;
    }
    uint32_t received = first_copy;

    while (received < payload_total) {
        if (!usb_read_packet(pkt, &len)) {
            write_ok = false;
            break;
        }
        uint32_t to_copy = std::min<uint32_t>(len, payload_total - received);
        if (buf_used + to_copy > MTP_XFER_CHUNK_SIZE) {
            if (!ssd_write_file_chunk(handle, write_offset, chunk_buf, buf_used, first_write, false)) {
                write_ok = false;
                break;
            }
            write_offset += buf_used;
            first_write = false;
            buf_used = 0;
        }
        if (to_copy > 0) {
            memcpy(chunk_buf + buf_used, pkt, to_copy);
            buf_used += to_copy;
            received += to_copy;
        }
    }

    if (write_ok && (buf_used > 0 || first_write)) {
        write_ok = ssd_write_file_chunk(handle, write_offset, chunk_buf, buf_used, first_write, false);
    }
    free(chunk_buf);

    if (!write_ok || !ssd_finish_write(handle, false)) {
        send_response(MTP_RESP_GENERAL_ERROR, tx_id);
        return;
    }
    send_response(MTP_RESP_OK, tx_id);
}

static void handle_object_prop_value(uint32_t tx_id, uint32_t handle, uint32_t prop_code) {
    SsdObjectInfo info;
    if (!ssd_stat_handle(handle, &info)) {
        send_response(MTP_RESP_INVALID_OBJECT_HANDLE, tx_id);
        return;
    }
    std::vector<uint8_t> d;
    switch (prop_code) {
        case MTP_OBJ_PROP_STORAGE_ID: push_u32(d, MTP_STORAGE_ID); break;
        case MTP_OBJ_PROP_OBJECT_FORMAT: push_u16(d, guess_format(info)); break;
        case MTP_OBJ_PROP_PROTECTION_STATUS: push_u16(d, 0); break;
        case MTP_OBJ_PROP_OBJECT_SIZE: push_u64(d, info.size); break;
        case MTP_OBJ_PROP_OBJECT_FILE_NAME:
        case MTP_OBJ_PROP_NAME:
            push_mtp_string(d, info.name);
            break;
        case MTP_OBJ_PROP_PARENT_OBJECT:
            push_u32(d, (info.parent_handle == SSD_ROOT_HANDLE) ? 0 : info.parent_handle);
            break;
        case MTP_OBJ_PROP_PERSISTENT_UID:
            push_u64(d, handle);
            push_u64(d, 0);
            break;
        default:
            send_response(MTP_RESP_OBJECT_PROP_NOT_SUPPORTED, tx_id);
            return;
    }
    send_data_container(MTP_OP_GET_OBJECT_PROP_VALUE, tx_id, d);
    send_response(MTP_RESP_OK, tx_id);
}

static void handle_set_object_prop_value(uint32_t tx_id, uint32_t handle, uint32_t prop_code) {
    std::vector<uint8_t> payload;
    if (!read_incoming_data_container(payload, nullptr)) {
        send_response(MTP_RESP_GENERAL_ERROR, tx_id);
        return;
    }
    if (prop_code != MTP_OBJ_PROP_OBJECT_FILE_NAME && prop_code != MTP_OBJ_PROP_NAME) {
        send_response(MTP_RESP_OBJECT_PROP_NOT_SUPPORTED, tx_id);
        return;
    }
    SsdObjectInfo info;
    if (!ssd_stat_handle(handle, &info)) {
        send_response(MTP_RESP_INVALID_OBJECT_HANDLE, tx_id);
        return;
    }
    size_t off = 0;
    String new_name = read_mtp_string(payload.data(), payload.size(), &off);
    if (new_name.length() == 0 || !ssd_rename_object(handle, info.parent_handle, new_name.c_str(), false)) {
        send_response(MTP_RESP_ACCESS_DENIED, tx_id);
        return;
    }
    send_response(MTP_RESP_OK, tx_id);
}

static void append_prop_elem_u16(std::vector<uint8_t>& d, uint32_t handle, uint16_t prop, uint16_t val) {
    push_u32(d, handle);
    push_u16(d, prop);
    push_u16(d, 0x0004);  // UINT16
    push_u16(d, val);
}

static void append_prop_elem_u32(std::vector<uint8_t>& d, uint32_t handle, uint16_t prop, uint32_t val) {
    push_u32(d, handle);
    push_u16(d, prop);
    push_u16(d, 0x0006);  // UINT32
    push_u32(d, val);
}

static void append_prop_elem_u64(std::vector<uint8_t>& d, uint32_t handle, uint16_t prop, uint64_t val) {
    push_u32(d, handle);
    push_u16(d, prop);
    push_u16(d, 0x0008);  // UINT64
    push_u64(d, val);
}

static void append_prop_elem_str(std::vector<uint8_t>& d, uint32_t handle, uint16_t prop, const String& val) {
    push_u32(d, handle);
    push_u16(d, prop);
    push_u16(d, 0xFFFF);  // String
    push_mtp_string(d, val);
}

static void append_prop_elem_uid(std::vector<uint8_t>& d, uint32_t handle, uint16_t prop) {
    push_u32(d, handle);
    push_u16(d, prop);
    push_u16(d, 0x000A);  // UINT128
    push_u64(d, handle);
    push_u64(d, 0);
}

static void append_object_props(std::vector<uint8_t>& d, uint32_t& count, const SsdObjectInfo& info, uint16_t req_prop) {
    auto match = [req_prop](uint16_t p) {
        return (req_prop == 0 || req_prop == 0xFFFFU || req_prop == p);
    };

    if (match(MTP_OBJ_PROP_STORAGE_ID)) {
        append_prop_elem_u32(d, info.handle, MTP_OBJ_PROP_STORAGE_ID, MTP_STORAGE_ID);
        count++;
    }
    if (match(MTP_OBJ_PROP_OBJECT_FORMAT)) {
        append_prop_elem_u16(d, info.handle, MTP_OBJ_PROP_OBJECT_FORMAT, guess_format(info));
        count++;
    }
    if (match(MTP_OBJ_PROP_PROTECTION_STATUS)) {
        append_prop_elem_u16(d, info.handle, MTP_OBJ_PROP_PROTECTION_STATUS, 0);
        count++;
    }
    if (match(MTP_OBJ_PROP_OBJECT_SIZE)) {
        append_prop_elem_u64(d, info.handle, MTP_OBJ_PROP_OBJECT_SIZE, info.size);
        count++;
    }
    if (match(MTP_OBJ_PROP_OBJECT_FILE_NAME)) {
        append_prop_elem_str(d, info.handle, MTP_OBJ_PROP_OBJECT_FILE_NAME, info.name);
        count++;
    }
    if (match(MTP_OBJ_PROP_PARENT_OBJECT)) {
        uint32_t p = (info.parent_handle == SSD_ROOT_HANDLE) ? 0 : info.parent_handle;
        append_prop_elem_u32(d, info.handle, MTP_OBJ_PROP_PARENT_OBJECT, p);
        count++;
    }
    if (match(MTP_OBJ_PROP_PERSISTENT_UID)) {
        append_prop_elem_uid(d, info.handle, MTP_OBJ_PROP_PERSISTENT_UID);
        count++;
    }
    if (match(MTP_OBJ_PROP_NAME)) {
        append_prop_elem_str(d, info.handle, MTP_OBJ_PROP_NAME, info.name);
        count++;
    }
}

static void handle_get_object_prop_list(uint32_t tx_id, uint32_t handle, uint32_t format, uint32_t prop_code, uint32_t group_code, uint32_t depth) {
    (void)group_code;
    std::vector<uint8_t> props_payload;
    uint32_t count = 0;
    uint16_t req_prop = static_cast<uint16_t>(prop_code & 0xFFFF);

    std::vector<SsdObjectInfo> targets;

    if (handle == 0 || handle == 0xFFFFFFFFU || handle == SSD_ROOT_HANDLE) {
        if (depth >= 1 || depth == 0xFFFFFFFFU) {
            ssd_list_dir_by_handle(SSD_ROOT_HANDLE, targets);
        }
    } else {
        SsdObjectInfo info;
        if (ssd_stat_handle(handle, &info)) {
            if (depth == 0 || !info.is_dir) {
                targets.push_back(info);
            } else {
                ssd_list_dir_by_handle(handle, targets);
            }
        }
    }

    for (const auto& item : targets) {
        if (format == 0 || format == 0xFFFFFFFFU || guess_format(item) == format) {
            append_object_props(props_payload, count, item, req_prop);
        }
    }

    std::vector<uint8_t> d;
    d.reserve(4 + props_payload.size());
    push_u32(d, count);
    d.insert(d.end(), props_payload.begin(), props_payload.end());

    send_data_container(MTP_OP_GET_OBJECT_PROP_LIST, tx_id, d);
    send_response(MTP_RESP_OK, tx_id);
}

static void handle_send_object_prop_list(uint32_t tx_id, uint32_t cmd_storage, uint32_t cmd_parent, uint32_t cmd_format) {
    std::vector<uint8_t> payload;
    if (!read_incoming_data_container(payload, nullptr)) {
        send_response(MTP_RESP_GENERAL_ERROR, tx_id);
        return;
    }
    if (payload.size() < 4) {
        send_response(MTP_RESP_GENERAL_ERROR, tx_id);
        return;
    }

    uint32_t num_props = payload[0] | (static_cast<uint32_t>(payload[1]) << 8) |
                         (static_cast<uint32_t>(payload[2]) << 16) | (static_cast<uint32_t>(payload[3]) << 24);

    uint32_t storage_id = (cmd_storage != 0) ? cmd_storage : MTP_STORAGE_ID;
    uint32_t parent = cmd_parent;
    uint16_t format = static_cast<uint16_t>(cmd_format);
    uint64_t file_size = 0;
    String filename;

    size_t off = 4;
    for (uint32_t i = 0; i < num_props && (off + 8) <= payload.size(); ++i) {
        off += 4;  // skip obj_handle
        uint16_t prop = payload[off] | (static_cast<uint16_t>(payload[off + 1]) << 8);
        off += 2;
        uint16_t type = payload[off] | (static_cast<uint16_t>(payload[off + 1]) << 8);
        off += 2;

        if (type == 0x0004) {  // UINT16
            if (off + 2 > payload.size()) break;
            uint16_t val = payload[off] | (static_cast<uint16_t>(payload[off + 1]) << 8);
            off += 2;
            if (prop == MTP_OBJ_PROP_OBJECT_FORMAT) format = val;
        } else if (type == 0x0006) {  // UINT32
            if (off + 4 > payload.size()) break;
            uint32_t val = payload[off] | (static_cast<uint16_t>(payload[off + 1]) << 8) |
                           (static_cast<uint32_t>(payload[off + 2]) << 16) | (static_cast<uint32_t>(payload[off + 3]) << 24);
            off += 4;
            if (prop == MTP_OBJ_PROP_STORAGE_ID) storage_id = val;
            else if (prop == MTP_OBJ_PROP_PARENT_OBJECT) parent = val;
        } else if (type == 0x0008) {  // UINT64
            if (off + 8 > payload.size()) break;
            uint64_t low = payload[off] | (static_cast<uint32_t>(payload[off + 1]) << 8) |
                           (static_cast<uint32_t>(payload[off + 2]) << 16) | (static_cast<uint32_t>(payload[off + 3]) << 24);
            uint64_t high = payload[off + 4] | (static_cast<uint32_t>(payload[off + 5]) << 8) |
                            (static_cast<uint32_t>(payload[off + 6]) << 16) | (static_cast<uint32_t>(payload[off + 7]) << 24);
            off += 8;
            if (prop == MTP_OBJ_PROP_OBJECT_SIZE) file_size = low | (high << 32);
        } else if (type == 0xFFFF) {  // String
            String s = read_mtp_string(payload.data(), payload.size(), &off);
            if (prop == MTP_OBJ_PROP_OBJECT_FILE_NAME || prop == MTP_OBJ_PROP_NAME) {
                if (filename.length() == 0) filename = s;
            }
        } else if (type == 0x000A) {  // UINT128
            off += 16;
        } else {
            break;
        }
    }

    if (parent == 0 || parent == 0xFFFFFFFFU) {
        parent = SSD_ROOT_HANDLE;
    }
    if (filename.length() == 0) {
        filename = "New_Item";
    }

    bool is_dir = (format == MTP_FMT_ASSOCIATION);
    if (is_dir) {
        uint32_t new_handle = SSD_INVALID_HANDLE;
        if (!ssd_create_object(parent, filename.c_str(), true, &new_handle, false)) {
            send_response(MTP_RESP_ACCESS_DENIED, tx_id);
            return;
        }
        s_has_pending_send = false;
        uint32_t params[3] = {storage_id, (parent == SSD_ROOT_HANDLE) ? 0 : parent, new_handle};
        send_response(MTP_RESP_OK, tx_id, params, 3);
        return;
    }

    uint32_t new_handle = SSD_INVALID_HANDLE;
    if (!ssd_create_object(parent, filename.c_str(), false, &new_handle, false)) {
        send_response(MTP_RESP_ACCESS_DENIED, tx_id);
        return;
    }
    s_has_pending_send = true;
    s_pending_parent = new_handle;
    s_pending_name = filename;
    s_pending_size = static_cast<uint32_t>(file_size);

    uint32_t params[3] = {storage_id, (parent == SSD_ROOT_HANDLE) ? 0 : parent, new_handle};
    send_response(MTP_RESP_OK, tx_id, params, 3);
}

static void process_command(const MtpCommandContainer& cmd) {
    uint16_t op = cmd.hdr.code;
    uint32_t tx = cmd.hdr.transaction_id;

    if (op == MTP_OP_GET_DEVICE_INFO) {
        handle_get_device_info(tx);
        return;
    }
    if (op == MTP_OP_OPEN_SESSION) {
        if (s_session_open && cmd.params[0] == s_session_id) {
            send_response(MTP_RESP_SESSION_ALREADY_OPEN, tx);
            return;
        }
        s_session_id = cmd.params[0];
        s_session_open = true;
        send_response(MTP_RESP_OK, tx);
        return;
    }
    if (op == MTP_OP_CLOSE_SESSION) {
        s_session_open = false;
        s_session_id = 0;
        send_response(MTP_RESP_OK, tx);
        return;
    }
    if (!s_session_open) {
        send_response(MTP_RESP_SESSION_NOT_OPEN, tx);
        return;
    }

    switch (op) {
        case MTP_OP_GET_STORAGE_IDS: {
            std::vector<uint8_t> d;
            push_u32_array(d, {MTP_STORAGE_ID});
            send_data_container(op, tx, d);
            send_response(MTP_RESP_OK, tx);
            break;
        }
        case MTP_OP_GET_STORAGE_INFO:
            handle_get_storage_info(tx, cmd.params[0]);
            break;
        case MTP_OP_GET_NUM_OBJECTS: {
            uint32_t parent = (cmd.params[2] == 0) ? SSD_ROOT_HANDLE : cmd.params[2];
            std::vector<SsdObjectInfo> entries;
            if (!ssd_list_dir_by_handle(parent, entries)) {
                send_response(MTP_RESP_INVALID_PARENT_OBJECT, tx);
                break;
            }
            uint32_t count = static_cast<uint32_t>(entries.size());
            send_response(MTP_RESP_OK, tx, &count, 1);
            break;
        }
        case MTP_OP_GET_OBJECT_HANDLES:
            handle_get_object_handles(tx, cmd.params[0], cmd.params[1], cmd.params[2]);
            break;
        case MTP_OP_GET_OBJECT_INFO:
            handle_get_object_info(tx, cmd.params[0]);
            break;
        case MTP_OP_GET_OBJECT:
            handle_get_object(tx, cmd.params[0], 0, 0xFFFFFFFFULL, op);
            break;
        case MTP_OP_GET_PARTIAL_OBJECT:
            handle_get_object(tx, cmd.params[0], cmd.params[1], cmd.params[2], op);
            break;
        case MTP_OP_DELETE_OBJECT:
            if (ssd_delete_object(cmd.params[0], false)) {
                send_response(MTP_RESP_OK, tx);
            } else {
                send_response(MTP_RESP_INVALID_OBJECT_HANDLE, tx);
            }
            break;
        case MTP_OP_SEND_OBJECT_INFO:
            handle_send_object_info(tx, cmd.params[0], cmd.params[1]);
            break;
        case MTP_OP_SEND_OBJECT:
            handle_send_object(tx);
            break;
        case MTP_OP_GET_DEVICE_PROP_DESC:
        case MTP_OP_GET_DEVICE_PROP_VALUE:
            if (cmd.params[0] == MTP_PROP_DEVICE_FRIENDLY_NAME) {
                std::vector<uint8_t> d;
                if (op == MTP_OP_GET_DEVICE_PROP_DESC) {
                    push_u16(d, MTP_PROP_DEVICE_FRIENDLY_NAME);
                    push_u16(d, 0xFFFF);  // String
                    push_u8(d, 0x00);     // Get only
                    push_mtp_string(d, "ESP32-S3 SD");
                    push_mtp_string(d, "ESP32-S3 SD");
                    push_u8(d, 0x00);  // FormFlag: None
                } else {
                    push_mtp_string(d, "ESP32-S3 SD");
                }
                send_data_container(op, tx, d);
                send_response(MTP_RESP_OK, tx);
            } else {
                send_response(MTP_RESP_DEVICE_PROP_NOT_SUPPORTED, tx);
            }
            break;
        case MTP_OP_GET_OBJECT_PROPS_SUPPORTED: {
            std::vector<uint8_t> d;
            push_u16_array(d, {
                MTP_OBJ_PROP_STORAGE_ID, MTP_OBJ_PROP_OBJECT_FORMAT,
                MTP_OBJ_PROP_PROTECTION_STATUS, MTP_OBJ_PROP_OBJECT_SIZE,
                MTP_OBJ_PROP_OBJECT_FILE_NAME, MTP_OBJ_PROP_PARENT_OBJECT,
                MTP_OBJ_PROP_PERSISTENT_UID, MTP_OBJ_PROP_NAME
            });
            send_data_container(op, tx, d);
            send_response(MTP_RESP_OK, tx);
            break;
        }
        case MTP_OP_GET_OBJECT_PROP_DESC: {
            uint16_t prop = static_cast<uint16_t>(cmd.params[0]);
            std::vector<uint8_t> d;
            push_u16(d, prop);
            if (prop == MTP_OBJ_PROP_OBJECT_FILE_NAME || prop == MTP_OBJ_PROP_NAME) {
                push_u16(d, 0xFFFF);  // String
                push_u8(d, 0x01);     // Get/Set
                push_mtp_string(d, "");
                push_u32(d, 0);
                push_u8(d, 0);
            } else if (prop == MTP_OBJ_PROP_OBJECT_SIZE) {
                push_u16(d, 0x0008);  // UINT64
                push_u8(d, 0x00);
                push_u64(d, 0);
                push_u32(d, 0);
                push_u8(d, 0);
            } else if (prop == MTP_OBJ_PROP_OBJECT_FORMAT || prop == MTP_OBJ_PROP_PROTECTION_STATUS) {
                push_u16(d, 0x0004);  // UINT16
                push_u8(d, 0x00);
                push_u16(d, 0);
                push_u32(d, 0);
                push_u8(d, 0);
            } else {
                push_u16(d, 0x0006);  // UINT32
                push_u8(d, 0x00);
                push_u32(d, 0);
                push_u32(d, 0);
                push_u8(d, 0);
            }
            send_data_container(op, tx, d);
            send_response(MTP_RESP_OK, tx);
            break;
        }
        case MTP_OP_GET_OBJECT_PROP_VALUE:
            handle_object_prop_value(tx, cmd.params[0], cmd.params[1]);
            break;
        case MTP_OP_SET_OBJECT_PROP_VALUE:
            handle_set_object_prop_value(tx, cmd.params[0], cmd.params[1]);
            break;
        case MTP_OP_GET_OBJECT_PROP_LIST:
            handle_get_object_prop_list(tx, cmd.params[0], cmd.params[1], cmd.params[2], cmd.params[3], cmd.params[4]);
            break;
        case MTP_OP_SEND_OBJECT_PROP_LIST:
            handle_send_object_prop_list(tx, cmd.params[0], cmd.params[1], cmd.params[2]);
            break;
        default:
            send_response(MTP_RESP_OPERATION_NOT_SUPPORTED, tx);
            break;
    }
}

static void mtp_worker_task(void* arg) {
    (void)arg;
    uint8_t pkt[MTP_EP_SIZE];
    uint32_t len = 0;

    for (;;) {
        if (!usb_read_packet(pkt, &len)) {
            continue;
        }
        if (len < sizeof(MtpContainerHeader)) {
            continue;
        }
        MtpCommandContainer cmd = {};
        memcpy(&cmd, pkt, std::min<size_t>(len, sizeof(cmd)));
        if (cmd.hdr.type != MTP_CONTAINER_COMMAND) {
            continue;
        }
        s_busy = true;
        process_command(cmd);
        s_busy = false;
    }
}

// ============================================================================
// TinyUSB Custom Class Driver & Descriptor Loader
// ============================================================================

static void mtp_drv_init(void) {
    if (!s_rx_sem) s_rx_sem = xSemaphoreCreateBinary();
    if (!s_tx_sem) s_tx_sem = xSemaphoreCreateBinary();
    if (!s_evt_sem) s_evt_sem = xSemaphoreCreateBinary();
}
static bool mtp_drv_deinit(void) { return true; }

static void mtp_drv_reset(uint8_t rhport) {
    (void)rhport;
    s_mounted = false;
    s_rx_armed = false;
    s_session_open = false;
    s_has_pending_send = false;
}

static uint16_t mtp_drv_open(uint8_t rhport, tusb_desc_interface_t const* desc_intf, uint16_t max_len) {
    if (desc_intf->bInterfaceClass != MTP_ITF_CLASS ||
        desc_intf->bInterfaceSubClass != MTP_ITF_SUBCLASS ||
        desc_intf->bInterfaceProtocol != MTP_ITF_PROTOCOL) {
        return 0;
    }
    if (max_len < TUD_MTP_DESC_LEN) {
        return 0;
    }

    uint8_t const* p_desc = tu_desc_next(desc_intf);
    uint8_t ep_in = 0, ep_out = 0, ep_evt = 0;

    for (uint8_t i = 0; i < desc_intf->bNumEndpoints; ++i) {
        tusb_desc_endpoint_t const* desc_ep = reinterpret_cast<tusb_desc_endpoint_t const*>(p_desc);
        if (desc_ep->bDescriptorType != TUSB_DESC_ENDPOINT) {
            return 0;
        }
        if (!usbd_edpt_open(rhport, desc_ep)) {
            return 0;
        }
        if (desc_ep->bmAttributes.xfer == TUSB_XFER_BULK) {
            if (tu_edpt_dir(desc_ep->bEndpointAddress) == TUSB_DIR_IN) {
                ep_in = desc_ep->bEndpointAddress;
            } else {
                ep_out = desc_ep->bEndpointAddress;
            }
        } else if (desc_ep->bmAttributes.xfer == TUSB_XFER_INTERRUPT) {
            ep_evt = desc_ep->bEndpointAddress;
        }
        p_desc = tu_desc_next(p_desc);
    }

    s_rhport = rhport;
    s_itf_num = desc_intf->bInterfaceNumber;
    s_ep_in = ep_in;
    s_ep_out = ep_out;
    s_ep_evt = ep_evt;
    s_mounted = true;
    s_rx_armed = true;
    usbd_edpt_xfer(rhport, s_ep_out, s_rx_pkt, MTP_EP_SIZE, false);

    return TUD_MTP_DESC_LEN;
}

static bool mtp_drv_control_xfer_cb(uint8_t rhport, uint8_t stage, tusb_control_request_t const* request) {
    if (request->bmRequestType_bit.type != TUSB_REQ_TYPE_CLASS ||
        request->bmRequestType_bit.recipient != TUSB_REQ_RCPT_INTERFACE ||
        request->wIndex != s_itf_num) {
        return false;
    }
    if (stage != CONTROL_STAGE_SETUP) {
        return true;
    }
    switch (request->bRequest) {
        case 0x64:  // Cancel Request
        case 0x66:  // Device Reset
            s_has_pending_send = false;
            return tud_control_status(rhport, request);
        case 0x67: {  // Get Device Status
            static uint16_t status[2];
            status[0] = 4;
            status[1] = s_busy ? 0x2019 : MTP_RESP_OK;
            return tud_control_xfer(rhport, request, status, sizeof(status));
        }
        default:
            return false;
    }
}

static bool mtp_drv_xfer_cb(uint8_t rhport, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes) {
    (void)rhport;
    (void)result;
    if (ep_addr == s_ep_out) {
        s_rx_armed = false;
        s_rx_pkt_len = xferred_bytes;
        if (s_rx_sem) xSemaphoreGive(s_rx_sem);
        return true;
    }
    if (ep_addr == s_ep_in) {
        if (s_tx_sem) xSemaphoreGive(s_tx_sem);
        return true;
    }
    if (ep_addr == s_ep_evt) {
        if (s_evt_sem) xSemaphoreGive(s_evt_sem);
        return true;
    }
    return false;
}

static const usbd_class_driver_t s_mtp_driver = {
    .name = "mtp",
    .init = mtp_drv_init,
    .deinit = mtp_drv_deinit,
    .reset = mtp_drv_reset,
    .open = mtp_drv_open,
    .control_xfer_cb = mtp_drv_control_xfer_cb,
    .xfer_cb = mtp_drv_xfer_cb,
    .xfer_isr = nullptr,
    .sof = nullptr,
};

static uint16_t tusb_mtp_load_descriptor(uint8_t* dst, uint8_t* itf) {
    uint8_t str_index = tinyusb_add_string_descriptor("MTP");
    uint8_t ep_bulk = tinyusb_get_free_duplex_endpoint();
    uint8_t ep_evt = tinyusb_get_free_in_endpoint();
    if (ep_bulk == 0 || ep_evt == 0) {
        return 0;
    }

    uint8_t desc[TUD_MTP_DESC_LEN] = {
        // Interface Descriptor
        9, TUSB_DESC_INTERFACE, *itf, 0, 3, MTP_ITF_CLASS, MTP_ITF_SUBCLASS, MTP_ITF_PROTOCOL, str_index,
        // Endpoint Bulk IN
        7, TUSB_DESC_ENDPOINT, static_cast<uint8_t>(0x80 | ep_bulk), TUSB_XFER_BULK, U16_TO_U8S_LE(MTP_EP_SIZE), 0,
        // Endpoint Bulk OUT
        7, TUSB_DESC_ENDPOINT, ep_bulk, TUSB_XFER_BULK, U16_TO_U8S_LE(MTP_EP_SIZE), 0,
        // Endpoint Interrupt IN
        7, TUSB_DESC_ENDPOINT, static_cast<uint8_t>(0x80 | ep_evt), TUSB_XFER_INTERRUPT, U16_TO_U8S_LE(MTP_EP_SIZE), 16,
    };

    *itf += 1;
    memcpy(dst, desc, TUD_MTP_DESC_LEN);
    return TUD_MTP_DESC_LEN;
}

struct MtpAutoRegister {
    MtpAutoRegister() {
        tinyusb_enable_interface(USB_INTERFACE_CUSTOM, TUD_MTP_DESC_LEN, tusb_mtp_load_descriptor);
    }
};
static MtpAutoRegister s_mtp_auto_register;

}  // namespace

extern "C" usbd_class_driver_t const* usbd_app_driver_get_cb(uint8_t* driver_count) {
    *driver_count = 1;
    return &s_mtp_driver;
}

void usb_mtp_init() {
    if (s_worker_task != nullptr) {
        return;
    }
    if (!s_rx_sem) s_rx_sem = xSemaphoreCreateBinary();
    if (!s_tx_sem) s_tx_sem = xSemaphoreCreateBinary();
    if (!s_evt_sem) s_evt_sem = xSemaphoreCreateBinary();
    xTaskCreatePinnedToCore(mtp_worker_task, "mtp_worker", 8192, nullptr, 4, &s_worker_task, 1);
    ssd_set_mtp_event_callback(usb_mtp_notify_event);
    if (s_mounted && !s_rx_armed) {
        request_arm_rx();
    }
    Serial.println("[MTP] USB MTP responder initialized.");
}

void usb_mtp_notify_event(uint16_t event_code, uint32_t param1) {
    if (!s_mounted || !s_session_open || s_ep_evt == 0) {
        return;
    }
    static uint8_t evt_buf[16] __attribute__((aligned(4)));
    MtpContainerHeader hdr;
    hdr.length = sizeof(evt_buf);
    hdr.type = MTP_CONTAINER_EVENT;
    hdr.code = event_code;
    hdr.transaction_id = 0xFFFFFFFFU;
    memcpy(evt_buf, &hdr, sizeof(hdr));
    memcpy(evt_buf + sizeof(hdr), &param1, sizeof(param1));

    if (usbd_edpt_xfer(s_rhport, s_ep_evt, evt_buf, sizeof(evt_buf), false)) {
        xSemaphoreTake(s_evt_sem, pdMS_TO_TICKS(500));
    }
}

bool usb_mtp_is_session_open() {
    return s_session_open;
}

#else

void usb_mtp_init() {}
void usb_mtp_notify_event(uint16_t, uint32_t) {}
bool usb_mtp_is_session_open() { return false; }

#endif
