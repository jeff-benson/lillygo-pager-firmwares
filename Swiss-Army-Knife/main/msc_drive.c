// Read-only USB drive (mass storage, bulk-only transport + SCSI) for sniffer mode.
//
// The drive's content is a FAT12 disk image generated at build time by
// tools/make-drive.py (bridge app + scripts + README) and embedded in flash. Only the
// used part of the image is stored; sectors past it read as zeros.
//
// This is a minimal TinyUSB application class driver instead of esp_tinyusb's MSC
// support, which is built around a writable FAT partition. The host sees the medium as
// write-protected, so it mounts it read-only and never tries to write.

#include <string.h>
#include "class/msc/msc.h"
#include "device/usbd_pvt.h"
#include "esp_log.h"
#include "tusb.h"

static const char *TAG = "msc_drive";

#define SECTOR_SIZE   512
#define TOTAL_SECTORS 4096        // 2 MB volume; must match tools/make-drive.py
#define XFER_SIZE     4096        // bytes per READ(10) data transfer

extern const uint8_t drive_img_start[] asm("_binary_drive_img_start");
extern const uint8_t drive_img_end[] asm("_binary_drive_img_end");

enum { ST_CMD, ST_DATA_IN, ST_STATUS, ST_STATUS_SENT, ST_NEED_RESET };

typedef struct {
    uint8_t rhport;
    uint8_t itf;
    uint8_t ep_in, ep_out;
    uint8_t stage;
    msc_cbw_t cbw;
    msc_csw_t csw;
    uint32_t total;          // bytes we will send in the data stage
    uint32_t sent;
    uint32_t lba;            // READ(10) progress
    uint8_t sense_key, asc, ascq;
} drive_t;

static drive_t s_d;

// Endpoint buffers must be DMA-capable RAM (the image itself lives in flash).
CFG_TUD_MEM_SECTION static struct {
    TUD_EPBUF_DEF(cmd, 64);
    TUD_EPBUF_DEF(data, XFER_SIZE);
} s_buf;

static void set_sense(uint8_t key, uint8_t asc, uint8_t ascq)
{
    s_d.sense_key = key;
    s_d.asc = asc;
    s_d.ascq = ascq;
}

static bool is_in(void)
{
    return (s_d.cbw.dir & 0x80) != 0;
}

static bool prepare_cbw(void)
{
    s_d.stage = ST_CMD;
    return usbd_edpt_xfer(s_d.rhport, s_d.ep_out, s_buf.cmd, sizeof(msc_cbw_t), false);
}

static bool send_csw(void)
{
    s_d.csw.signature = MSC_CSW_SIGNATURE;
    s_d.csw.tag = s_d.cbw.tag;
    s_d.csw.data_residue = s_d.cbw.total_bytes > s_d.sent ? s_d.cbw.total_bytes - s_d.sent : 0;
    s_d.stage = ST_STATUS_SENT;
    memcpy(s_buf.cmd, &s_d.csw, sizeof(msc_csw_t));
    return usbd_edpt_xfer(s_d.rhport, s_d.ep_in, s_buf.cmd, sizeof(msc_csw_t), false);
}

// Status stage. If the host expected more data than we sent, BOT says stall the IN
// endpoint first; the CSW then goes out when the host clears the stall.
static void do_status(void)
{
    s_d.stage = ST_STATUS;
    if (usbd_edpt_stalled(s_d.rhport, s_d.ep_in)) {
        return;
    }
    if (is_in() && s_d.cbw.total_bytes > s_d.sent) {
        usbd_edpt_stall(s_d.rhport, s_d.ep_in);
    } else {
        send_csw();
    }
}

static void fail(uint8_t key, uint8_t asc, uint8_t ascq)
{
    set_sense(key, asc, ascq);
    s_d.csw.status = MSC_CSW_STATUS_FAILED;
    if (s_d.cbw.total_bytes && !is_in()) {
        usbd_edpt_stall(s_d.rhport, s_d.ep_out);   // refuse the host's data
    }
    do_status();
}

static void read_chunk(void)
{
    uint32_t n = s_d.total - s_d.sent;
    if (n > XFER_SIZE) {
        n = XFER_SIZE;
    }
    size_t img_len = (size_t)(drive_img_end - drive_img_start);
    size_t off = (size_t)s_d.lba * SECTOR_SIZE + (s_d.sent % SECTOR_SIZE);
    memset(s_buf.data, 0, n);
    if (off < img_len) {
        memcpy(s_buf.data, drive_img_start + off, (img_len - off) < n ? (img_len - off) : n);
    }
    s_d.lba += n / SECTOR_SIZE;
    usbd_edpt_xfer(s_d.rhport, s_d.ep_in, s_buf.data, (uint16_t)n, false);
}

// Sends a small response (already in s_buf.data), trimmed to what the host asked for.
static void respond(uint32_t len)
{
    if (s_d.cbw.total_bytes == 0 || !is_in()) {
        s_d.csw.status = len ? MSC_CSW_STATUS_PHASE_ERROR : MSC_CSW_STATUS_PASSED;
        do_status();
        return;
    }
    s_d.total = len < s_d.cbw.total_bytes ? len : s_d.cbw.total_bytes;
    if (s_d.total == 0) {
        do_status();
        return;
    }
    s_d.stage = ST_DATA_IN;
    usbd_edpt_xfer(s_d.rhport, s_d.ep_in, s_buf.data, (uint16_t)s_d.total, false);
}

static void handle_scsi(void)
{
    const uint8_t *c = s_d.cbw.command;
    uint8_t *r = s_buf.data;
    s_d.csw.status = MSC_CSW_STATUS_PASSED;
    s_d.sent = 0;
    s_d.total = 0;

    switch (c[0]) {
    case SCSI_CMD_TEST_UNIT_READY:
    case SCSI_CMD_START_STOP_UNIT:
    case SCSI_CMD_PREVENT_ALLOW_MEDIUM_REMOVAL:
    case 0x35:                                    // SYNCHRONIZE CACHE (10)
        respond(0);
        break;

    case SCSI_CMD_INQUIRY: {
        memset(r, 0, 36);
        r[1] = 0x80;                              // removable medium
        r[2] = 0x02;                              // SPC-2
        r[3] = 0x02;                              // response data format
        r[4] = 36 - 5;
        memcpy(r + 8, "M5Stack ", 8);
        memcpy(r + 16, "AtomS3 Bridges  ", 16);
        memcpy(r + 32, "2.0 ", 4);
        respond(36);
        break;
    }

    case SCSI_CMD_REQUEST_SENSE:
        memset(r, 0, 18);
        r[0] = 0x70;                              // current error, fixed format
        r[2] = s_d.sense_key;
        r[7] = 10;
        r[12] = s_d.asc;
        r[13] = s_d.ascq;
        set_sense(0, 0, 0);
        respond(18);
        break;

    case SCSI_CMD_MODE_SENSE_6:
        memset(r, 0, 4);
        r[0] = 3;                                 // mode data length
        r[2] = 0x80;                              // write protected
        respond(4);
        break;

    case 0x5A:                                    // MODE SENSE (10)
        memset(r, 0, 8);
        r[1] = 6;
        r[3] = 0x80;                              // write protected
        respond(8);
        break;

    case SCSI_CMD_READ_CAPACITY_10: {
        uint32_t last = TOTAL_SECTORS - 1;
        r[0] = last >> 24; r[1] = last >> 16; r[2] = last >> 8; r[3] = last;
        r[4] = 0; r[5] = 0; r[6] = SECTOR_SIZE >> 8; r[7] = SECTOR_SIZE & 0xFF;
        respond(8);
        break;
    }

    case SCSI_CMD_READ_FORMAT_CAPACITY:
        memset(r, 0, 12);
        r[3] = 8;                                 // capacity list length
        r[4] = TOTAL_SECTORS >> 24; r[5] = TOTAL_SECTORS >> 16; r[6] = TOTAL_SECTORS >> 8; r[7] = TOTAL_SECTORS & 0xFF;
        r[8] = 0x02;                              // formatted media
        r[10] = SECTOR_SIZE >> 8;
        respond(12);
        break;

    case SCSI_CMD_READ_10: {
        uint32_t lba = ((uint32_t)c[2] << 24) | ((uint32_t)c[3] << 16) | ((uint32_t)c[4] << 8) | c[5];
        uint32_t count = ((uint32_t)c[7] << 8) | c[8];
        uint32_t bytes = count * SECTOR_SIZE;
        if (!is_in() || bytes != s_d.cbw.total_bytes) {
            s_d.csw.status = MSC_CSW_STATUS_PHASE_ERROR;
            do_status();
        } else if (lba + count > TOTAL_SECTORS) {
            fail(SCSI_SENSE_ILLEGAL_REQUEST, 0x21, 0x00);        // LBA out of range
        } else if (bytes == 0) {
            respond(0);
        } else {
            s_d.lba = lba;
            s_d.total = bytes;
            s_d.stage = ST_DATA_IN;
            read_chunk();
        }
        break;
    }

    case SCSI_CMD_WRITE_10:
        fail(SCSI_SENSE_DATA_PROTECT, 0x27, 0x00);               // write protected
        break;

    default:
        fail(SCSI_SENSE_ILLEGAL_REQUEST, 0x20, 0x00);            // invalid command
        break;
    }
}

// ---------------------------------------------------------------------------
// TinyUSB class driver
// ---------------------------------------------------------------------------
static void drv_init(void)
{
    memset(&s_d, 0, sizeof(s_d));
}

static bool drv_deinit(void)
{
    return true;
}

static void drv_reset(uint8_t rhport)
{
    memset(&s_d, 0, sizeof(s_d));
}

static uint16_t drv_open(uint8_t rhport, tusb_desc_interface_t const *itf, uint16_t max_len)
{
    if (itf->bInterfaceClass != TUSB_CLASS_MSC || itf->bInterfaceSubClass != MSC_SUBCLASS_SCSI ||
        itf->bInterfaceProtocol != MSC_PROTOCOL_BOT) {
        return 0;
    }
    uint16_t len = sizeof(tusb_desc_interface_t) + 2 * sizeof(tusb_desc_endpoint_t);
    if (max_len < len) {
        return 0;
    }
    s_d.rhport = rhport;
    s_d.itf = itf->bInterfaceNumber;
    if (!usbd_open_edpt_pair(rhport, tu_desc_next(itf), 2, TUSB_XFER_BULK, &s_d.ep_out, &s_d.ep_in)) {
        return 0;
    }
    prepare_cbw();
    ESP_LOGI(TAG, "drive attached (%u KB of image data)", (unsigned)((drive_img_end - drive_img_start) / 1024));
    return len;
}

static bool drv_control(uint8_t rhport, uint8_t stage, tusb_control_request_t const *req)
{
    if (stage != CONTROL_STAGE_SETUP) {
        return true;
    }
    // Clear Feature (endpoint halt): resume after a stall.
    if (req->bmRequestType_bit.type == TUSB_REQ_TYPE_STANDARD &&
        req->bmRequestType_bit.recipient == TUSB_REQ_RCPT_ENDPOINT && req->bRequest == TUSB_REQ_CLEAR_FEATURE &&
        req->wValue == TUSB_REQ_FEATURE_EDPT_HALT) {
        uint8_t ep = tu_u16_low(req->wIndex);
        if (s_d.stage == ST_NEED_RESET) {
            usbd_edpt_stall(rhport, ep);              // only a BOT reset recovers from this
        } else if (ep == s_d.ep_in && s_d.stage == ST_STATUS) {
            send_csw();
        } else if (ep == s_d.ep_out && s_d.stage == ST_CMD && usbd_edpt_ready(rhport, s_d.ep_out)) {
            prepare_cbw();
        }
        return true;
    }
    if (req->bmRequestType_bit.type != TUSB_REQ_TYPE_CLASS) {
        return false;
    }
    switch (req->bRequest) {
    case MSC_REQ_RESET:
        s_d.stage = ST_CMD;
        set_sense(0, 0, 0);
        tud_control_status(rhport, req);
        return true;
    case MSC_REQ_GET_MAX_LUN: {
        static uint8_t maxlun = 0;               // one LUN
        return tud_control_xfer(rhport, req, &maxlun, 1);
    }
    default:
        return false;
    }
}

static bool drv_xfer(uint8_t rhport, uint8_t ep, xfer_result_t result, uint32_t n)
{
    switch (s_d.stage) {
    case ST_CMD: {
        if (ep != s_d.ep_out) {
            return true;
        }
        uint32_t sig = tu_le32toh(tu_unaligned_read32(s_buf.cmd));
        if (n != sizeof(msc_cbw_t) || sig != MSC_CBW_SIGNATURE) {
            // Invalid CBW: stall both endpoints until the host does a reset recovery.
            s_d.stage = ST_NEED_RESET;
            usbd_edpt_stall(rhport, s_d.ep_in);
            usbd_edpt_stall(rhport, s_d.ep_out);
            return true;
        }
        memcpy(&s_d.cbw, s_buf.cmd, sizeof(msc_cbw_t));
        handle_scsi();
        break;
    }
    case ST_DATA_IN:
        if (ep != s_d.ep_in) {
            return true;
        }
        s_d.sent += n;
        if (s_d.sent < s_d.total && s_d.cbw.command[0] == SCSI_CMD_READ_10) {
            read_chunk();
        } else {
            do_status();
        }
        break;
    case ST_STATUS_SENT:
        if (ep == s_d.ep_in && n == sizeof(msc_csw_t)) {
            if (!usbd_edpt_stalled(rhport, s_d.ep_out)) {
                prepare_cbw();
            } else {
                s_d.stage = ST_CMD;
            }
        }
        break;
    default:
        break;
    }
    return true;
}

static const usbd_class_driver_t s_driver = {
    .name = "msc_drive",
    .init = drv_init,
    .deinit = drv_deinit,
    .reset = drv_reset,
    .open = drv_open,
    .control_xfer_cb = drv_control,
    .xfer_cb = drv_xfer,
};

// Extra class drivers for TinyUSB. open() only accepts mass-storage interfaces, which
// only the sniffer personality has, so other modes are unaffected.
usbd_class_driver_t const *usbd_app_driver_get_cb(uint8_t *count)
{
    *count = 1;
    return &s_driver;
}
