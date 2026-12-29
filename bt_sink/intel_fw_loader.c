#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <setupapi.h>
#include <winusb.h>
#include <initguid.h>

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "intel_fw_loader.h"

/* Standard USB device interface GUID: {A5DCBF10-6530-11D2-901F-00C04FB951ED} */
DEFINE_GUID(LOCAL_GUID_DEVINTERFACE_USB_DEVICE,
            0xA5DCBF10L, 0x6530, 0x11D2, 0x90, 0x1F, 0x00, 0xC0, 0x4F, 0xB9, 0x51, 0xED);

#define INTEL_BT_VID_PID_MATCH "vid_8087&pid_0033"
#define INTEL_FW_SFI_NAME      "ibt-0040-0041.sfi"
#define INTEL_FW_DDC_NAME      "ibt-0040-0041.ddc"

/* Intel HCI Vendor Opcodes */
#define HCI_OP_INTEL_RESET         0xFC01
#define HCI_OP_INTEL_READ_VERSION  0xFC05
#define HCI_OP_INTEL_SECURE_SEND   0xFC09
#define HCI_OP_INTEL_WRITE_DDC     0xFC8B

/* Intel TLV tags (0xFC05 with param 0xFF) */
#define INTEL_TLV_IMG_TYPE         0x1C
#define INTEL_TLV_SBE_TYPE         0x2F

/* Intel image types */
#define INTEL_IMG_BOOTLOADER       0x01
#define INTEL_IMG_OPERATIONAL      0x03

/* Standard Intel USB Bluetooth endpoints */
#define EP_EVT_IN                  0x81
#define EP_ACL_OUT                 0x02

static int contains_ci(const char *haystack, const char *needle) {
    if (!haystack || !needle || !needle[0]) return 0;
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; ++p) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            ++i;
        }
        if (i == nlen) return 1;
    }
    return 0;
}

static void get_exe_dir(char *out, size_t cap) {
    DWORD len = GetModuleFileNameA(NULL, out, (DWORD)cap);
    if (len == 0 || len >= cap) {
        snprintf(out, cap, ".");
        return;
    }
    char *slash = strrchr(out, '\\');
    if (!slash) slash = strrchr(out, '/');
    if (slash) *slash = '\0';
}

static uint8_t *load_file_bytes(const char *path, size_t *out_size) {
    *out_size = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz <= 0) { fclose(f); return NULL; }
    rewind(f);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) { fclose(f); return NULL; }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (rd != (size_t)sz) { free(buf); return NULL; }
    *out_size = rd;
    return buf;
}

static int find_firmware_file(const char *fw_dir, const char *filename, char *out_path, size_t cap) {
    char exe_dir[MAX_PATH];
    get_exe_dir(exe_dir, sizeof(exe_dir));

    const char *candidates[4];
    char buf0[MAX_PATH], buf1[MAX_PATH], buf2[MAX_PATH], buf3[MAX_PATH];
    int n = 0;

    if (fw_dir && fw_dir[0]) {
        snprintf(buf0, sizeof(buf0), "%s\\%s", fw_dir, filename);
        candidates[n++] = buf0;
    }
    snprintf(buf1, sizeof(buf1), "%s\\%s", exe_dir, filename);
    candidates[n++] = buf1;

    snprintf(buf2, sizeof(buf2), "%s\\firmware\\%s", exe_dir, filename);
    candidates[n++] = buf2;

    snprintf(buf3, sizeof(buf3), "%s", filename);
    candidates[n++] = buf3;

    for (int i = 0; i < n; ++i) {
        DWORD attr = GetFileAttributesA(candidates[i]);
        if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
            snprintf(out_path, cap, "%s", candidates[i]);
            return 1;
        }
    }
    return 0;
}

static int find_intel_usb_path(char *out_path, size_t cap) {
    HDEVINFO dev_info = SetupDiGetClassDevsA(
        &LOCAL_GUID_DEVINTERFACE_USB_DEVICE,
        NULL, NULL,
        DIGCF_PRESENT | DIGCF_DEVICEINTERFACE
    );
    if (dev_info == INVALID_HANDLE_VALUE) return 0;

    SP_DEVICE_INTERFACE_DATA if_data;
    if_data.cbSize = sizeof(if_data);

    int found = 0;
    for (DWORD idx = 0; SetupDiEnumDeviceInterfaces(dev_info, NULL, &LOCAL_GUID_DEVINTERFACE_USB_DEVICE, idx, &if_data); ++idx) {
        DWORD req_size = 0;
        SetupDiGetDeviceInterfaceDetailA(dev_info, &if_data, NULL, 0, &req_size, NULL);
        if (req_size == 0) continue;

        SP_DEVICE_INTERFACE_DETAIL_DATA_A *detail = (SP_DEVICE_INTERFACE_DETAIL_DATA_A *)malloc(req_size);
        if (!detail) continue;
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A);

        if (SetupDiGetDeviceInterfaceDetailA(dev_info, &if_data, detail, req_size, NULL, NULL)) {
            if (contains_ci(detail->DevicePath, INTEL_BT_VID_PID_MATCH)) {
                snprintf(out_path, cap, "%s", detail->DevicePath);
                found = 1;
                free(detail);
                break;
            }
        }
        free(detail);
    }

    SetupDiDestroyDeviceInfoList(dev_info);
    return found;
}

static int send_hci_cmd_ctrl(WINUSB_INTERFACE_HANDLE winusb, uint16_t opcode,
                             const uint8_t *params, uint8_t plen) {
    uint8_t pkt[260];
    pkt[0] = (uint8_t)(opcode & 0xFF);
    pkt[1] = (uint8_t)((opcode >> 8) & 0xFF);
    pkt[2] = plen;
    if (plen > 0 && params) {
        memcpy(pkt + 3, params, plen);
    }

    WINUSB_SETUP_PACKET setup;
    memset(&setup, 0, sizeof(setup));
    setup.RequestType = 0x20; /* Host-to-device | Class | Device */
    setup.Request     = 0x00;
    setup.Value       = 0x0000;
    setup.Index       = 0x0000;
    setup.Length      = (USHORT)(3 + plen);

    ULONG transferred = 0;
    if (!WinUsb_ControlTransfer(winusb, setup, pkt, (ULONG)(3 + plen), &transferred, NULL)) {
        return -1;
    }
    return 0;
}

static int send_hci_cmd_bulk(WINUSB_INTERFACE_HANDLE winusb, uint16_t opcode,
                             const uint8_t *params, uint8_t plen) {
    uint8_t pkt[260];
    pkt[0] = (uint8_t)(opcode & 0xFF);
    pkt[1] = (uint8_t)((opcode >> 8) & 0xFF);
    pkt[2] = plen;
    if (plen > 0 && params) {
        memcpy(pkt + 3, params, plen);
    }

    ULONG transferred = 0;
    if (!WinUsb_WritePipe(winusb, EP_ACL_OUT, pkt, (ULONG)(3 + plen), &transferred, NULL)) {
        return -1;
    }
    return 0;
}

static int read_hci_event(WINUSB_INTERFACE_HANDLE winusb, uint8_t *buf, ULONG cap, ULONG *out_len) {
    *out_len = 0;
    if (!WinUsb_ReadPipe(winusb, EP_EVT_IN, buf, cap, out_len, NULL)) {
        return -1;
    }
    return 0;
}

/* Wait for Command Complete (0x0E) matching opcode, skipping unrelated vendor/status events */
static int wait_cmd_complete(WINUSB_INTERFACE_HANDLE winusb, uint16_t expected_opcode,
                             uint8_t *evt_buf, ULONG cap, ULONG *out_len) {
    for (int attempt = 0; attempt < 32; ++attempt) {
        ULONG len = 0;
        if (read_hci_event(winusb, evt_buf, cap, &len) != 0) return -1;
        if (len >= 6 && evt_buf[0] == 0x0E) {
            uint16_t op = (uint16_t)evt_buf[3] | ((uint16_t)evt_buf[4] << 8);
            if (op == expected_opcode) {
                *out_len = len;
                return (evt_buf[5] == 0x00) ? 0 : -2;
            }
        }
    }
    return -1;
}

/* Send an Intel Secure Send (0xFC09) block split into <= 252 byte fragments */
static int intel_secure_send_block(WINUSB_INTERFACE_HANDLE winusb, uint8_t frag_type,
                                   const uint8_t *data, size_t len, int use_bulk) {
    uint8_t param[255];
    uint8_t evt[260];
    ULONG evt_len = 0;

    size_t offset = 0;
    while (offset < len) {
        size_t chunk = len - offset;
        if (chunk > 252) chunk = 252;

        param[0] = frag_type;
        memcpy(param + 1, data + offset, chunk);

        int rc = use_bulk
            ? send_hci_cmd_bulk(winusb, HCI_OP_INTEL_SECURE_SEND, param, (uint8_t)(1 + chunk))
            : send_hci_cmd_ctrl(winusb, HCI_OP_INTEL_SECURE_SEND, param, (uint8_t)(1 + chunk));
        if (rc != 0) return -1;

        /* Control-pipe secure send returns standard Command Complete (0x0E) on EP 0x81 */
        if (!use_bulk) {
            if (wait_cmd_complete(winusb, HCI_OP_INTEL_SECURE_SEND, evt, sizeof(evt), &evt_len) != 0) {
                return -2;
            }
        }
        offset += chunk;
    }
    return 0;
}

static int parse_tlv_version(const uint8_t *evt, ULONG evt_len, uint8_t *out_img_type, uint8_t *out_sbe_type) {
    *out_img_type = 0;
    *out_sbe_type = 0;
    if (evt_len < 7) return -1;

    /* evt[0]=0x0E, evt[1]=plen, evt[2]=num_hci, evt[3..4]=0xFC05, evt[5]=status */
    ULONG pos = 6;
    while (pos + 2 <= evt_len) {
        uint8_t tag = evt[pos];
        uint8_t tlen = evt[pos + 1];
        pos += 2;
        if (pos + tlen > evt_len) break;
        if (tag == INTEL_TLV_IMG_TYPE && tlen >= 1) {
            *out_img_type = evt[pos];
        } else if (tag == INTEL_TLV_SBE_TYPE && tlen >= 1) {
            *out_sbe_type = evt[pos];
        }
        pos += tlen;
    }
    return 0;
}

static int upload_sfi_firmware(WINUSB_INTERFACE_HANDLE winusb, const uint8_t *fw, size_t fw_len, uint8_t sbe_type) {
    /*
     * Intel TLV firmware (.sfi) layout:
     * - RSA header: 644 bytes (128 CSS + 256 PKey + 4 Exp + 256 Sig)
     * - Optional ECDSA header: 320 bytes (128 CSS + 96 PKey + 96 Sig) if sbe_type == 0x01
     *   (For AX211 TyP / ibt-0040-0041.sfi, check CSS header version at offset 0..3)
     */
    size_t hdr_offset = 0;
    size_t hdr_len = 644;

    if (fw_len < 644) {
        printf("Intel FW: .sfi file too small (%zu bytes)\n", fw_len);
        return -1;
    }

    /* Check if dual RSA+ECDSA header is present (CSS header v2 = 0x00020000 at offset 644) */
    if (sbe_type == 0x01 && fw_len >= 964) {
        uint32_t ver2 = (uint32_t)fw[644] | ((uint32_t)fw[645] << 8) |
                        ((uint32_t)fw[646] << 16) | ((uint32_t)fw[647] << 24);
        if (ver2 == 0x00020000U || ver2 == 0x00010000U) {
            /* Send ECDSA header (320 bytes starting at 644) */
            hdr_offset = 644;
            hdr_len = 320;
        }
    }

    printf("Intel FW: Sending %s header (%zu bytes)...\n",
           (hdr_len == 320) ? "ECDSA" : "RSA", hdr_len);

    /* Send CSS header (128 B) + Public Key + Signature with fragment type 0x00 */
    if (hdr_len == 644) {
        if (intel_secure_send_block(winusb, 0x00, fw + 0, 128, 0) != 0) return -1;
        if (intel_secure_send_block(winusb, 0x03, fw + 128, 256, 0) != 0) return -1;
        if (intel_secure_send_block(winusb, 0x03, fw + 384, 4, 0) != 0) return -1;
        if (intel_secure_send_block(winusb, 0x02, fw + 388, 256, 0) != 0) return -1;
    } else {
        if (intel_secure_send_block(winusb, 0x00, fw + hdr_offset, 128, 0) != 0) return -1;
        if (intel_secure_send_block(winusb, 0x03, fw + hdr_offset + 128, 96, 0) != 0) return -1;
        if (intel_secure_send_block(winusb, 0x02, fw + hdr_offset + 224, 96, 0) != 0) return -1;
    }

    size_t body_start = (hdr_offset == 644) ? 964 : 644;
    if (body_start == 644 && fw_len >= 964) {
        /* If dual header exists even when using RSA, skip ECDSA header to reach payload */
        uint32_t maybe_ecdsa = (uint32_t)fw[644] | ((uint32_t)fw[645] << 8) |
                               ((uint32_t)fw[646] << 16) | ((uint32_t)fw[647] << 24);
        if (maybe_ecdsa == 0x00020000U) {
            body_start = 964;
        }
    }

    printf("Intel FW: Uploading firmware body (%zu bytes)...\n", fw_len - body_start);

    /*
     * Body consists of packed HCI commands [op_lo, op_hi, plen, payload[plen]].
     * Group consecutive commands into 4-byte-aligned Secure Send (0xFC09, type 0x01)
     * chunks up to 252 bytes, sent over Control pipe for reliable per-chunk ACK.
     */
    size_t pos = body_start;
    uint8_t frag[256];
    size_t frag_len = 0;

    while (pos + 3 <= fw_len) {
        uint8_t plen = fw[pos + 2];
        size_t cmd_len = 3 + (size_t)plen;
        if (pos + cmd_len > fw_len) break;

        if (frag_len + cmd_len > 252) {
            if (intel_secure_send_block(winusb, 0x01, frag, frag_len, 0) != 0) {
                printf("Intel FW: Secure send failed at offset %zu\n", pos);
                return -2;
            }
            frag_len = 0;
        }

        memcpy(frag + frag_len, fw + pos, cmd_len);
        frag_len += cmd_len;
        pos += cmd_len;

        if ((frag_len % 4) == 0 && frag_len >= 200) {
            if (intel_secure_send_block(winusb, 0x01, frag, frag_len, 0) != 0) {
                printf("Intel FW: Secure send failed at offset %zu\n", pos);
                return -2;
            }
            frag_len = 0;
        }
    }

    if (frag_len > 0) {
        if (intel_secure_send_block(winusb, 0x01, frag, frag_len, 0) != 0) {
            printf("Intel FW: Final secure send chunk failed\n");
            return -2;
        }
    }

    /* Issue Intel Reset (0xFC01) to boot operational firmware */
    uint8_t reset_params[8] = { 0x00, 0x01, 0x00, 0x01, 0x00, 0x08, 0x04, 0x00 };
    if (send_hci_cmd_ctrl(winusb, HCI_OP_INTEL_RESET, reset_params, sizeof(reset_params)) != 0) {
        printf("Intel FW: Failed to send Intel Reset (0xFC01)\n");
        return -3;
    }

    /* Wait for Intel Bootup Event (0xFF, subevent 0x02) */
    uint8_t evt[260];
    ULONG evt_len = 0;
    int booted = 0;
    for (int i = 0; i < 20; ++i) {
        if (read_hci_event(winusb, evt, sizeof(evt), &evt_len) == 0) {
            if (evt_len >= 3 && evt[0] == 0xFF && evt[2] == 0x02) {
                booted = 1;
                break;
            }
        }
    }

    if (!booted) {
        printf("Intel FW: Warning - bootup event not observed; continuing after delay...\n");
        Sleep(400);
    } else {
        printf("Intel FW: Operational firmware booted cleanly!\n");
    }
    return 0;
}

static void apply_ddc_file(WINUSB_INTERFACE_HANDLE winusb, const char *ddc_path) {
    size_t ddc_len = 0;
    uint8_t *ddc = load_file_bytes(ddc_path, &ddc_len);
    if (!ddc) return;

    uint8_t evt[260];
    ULONG evt_len = 0;
    size_t pos = 0;
    int count = 0;

    while (pos < ddc_len) {
        uint8_t entry_len = ddc[pos];
        if (entry_len == 0 || pos + 1 + entry_len > ddc_len) break;
        if (send_hci_cmd_ctrl(winusb, HCI_OP_INTEL_WRITE_DDC, ddc + pos, (uint8_t)(1 + entry_len)) == 0) {
            wait_cmd_complete(winusb, HCI_OP_INTEL_WRITE_DDC, evt, sizeof(evt), &evt_len);
            ++count;
        }
        pos += 1 + entry_len;
    }

    free(ddc);
    printf("Intel FW: Applied %d DDC parameters from %s\n", count, ddc_path);
}

int intel_fw_loader_run(const char *fw_dir) {
    char dev_path[512];
    if (!find_intel_usb_path(dev_path, sizeof(dev_path))) {
        printf("Intel FW: AX211 (VID 8087 / PID 0033) not found on WinUSB; skipping pre-boot loader.\n");
        return 0;
    }

    HANDLE hDev = CreateFileA(
        dev_path,
        GENERIC_WRITE | GENERIC_READ,
        FILE_SHARE_WRITE | FILE_SHARE_READ,
        NULL,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
        NULL
    );
    if (hDev == INVALID_HANDLE_VALUE) {
        printf("Intel FW: Could not open WinUSB device handle (err %lu).\n", GetLastError());
        return -1;
    }

    WINUSB_INTERFACE_HANDLE winusb = NULL;
    if (!WinUsb_Initialize(hDev, &winusb)) {
        printf("Intel FW: WinUsb_Initialize failed (err %lu).\n", GetLastError());
        CloseHandle(hDev);
        return -1;
    }

    ULONG timeout_ms = 2000;
    WinUsb_SetPipePolicy(winusb, EP_EVT_IN, PIPE_TRANSFER_TIMEOUT, sizeof(timeout_ms), &timeout_ms);
    WinUsb_SetPipePolicy(winusb, EP_ACL_OUT, PIPE_TRANSFER_TIMEOUT, sizeof(timeout_ms), &timeout_ms);

    /* Query Intel Read Version TLV (0xFC05, param 0xFF) */
    uint8_t tlv_param = 0xFF;
    uint8_t evt[260];
    ULONG evt_len = 0;
    int result = 0;

    if (send_hci_cmd_ctrl(winusb, HCI_OP_INTEL_READ_VERSION, &tlv_param, 1) != 0 ||
        wait_cmd_complete(winusb, HCI_OP_INTEL_READ_VERSION, evt, sizeof(evt), &evt_len) != 0) {
        printf("Intel FW: 0xFC05 TLV query failed; letting BTstack proceed.\n");
        WinUsb_Free(winusb);
        CloseHandle(hDev);
        return 0;
    }

    uint8_t img_type = 0, sbe_type = 0;
    parse_tlv_version(evt, evt_len, &img_type, &sbe_type);

    if (img_type == INTEL_IMG_OPERATIONAL) {
        printf("Intel FW: AX211 already in Operational mode (img_type=0x03). Skipping upload.\n");
    } else if (img_type == INTEL_IMG_BOOTLOADER) {
        printf("Intel FW: AX211 in Bootloader mode (cold boot, img_type=0x01, sbe=0x%02X).\n", sbe_type);
        char sfi_path[MAX_PATH];
        if (!find_firmware_file(fw_dir, INTEL_FW_SFI_NAME, sfi_path, sizeof(sfi_path))) {
            printf("Intel FW: ERROR - %s not found next to exe or in firmware/ subfolder!\n", INTEL_FW_SFI_NAME);
            result = -2;
        } else {
            size_t fw_len = 0;
            uint8_t *fw_bytes = load_file_bytes(sfi_path, &fw_len);
            if (!fw_bytes) {
                printf("Intel FW: ERROR - Failed to read %s\n", sfi_path);
                result = -3;
            } else {
                printf("Intel FW: Loaded %s (%zu bytes)\n", sfi_path, fw_len);
                result = upload_sfi_firmware(winusb, fw_bytes, fw_len, sbe_type);
                free(fw_bytes);

                if (result == 0) {
                    char ddc_path[MAX_PATH];
                    if (find_firmware_file(fw_dir, INTEL_FW_DDC_NAME, ddc_path, sizeof(ddc_path))) {
                        apply_ddc_file(winusb, ddc_path);
                    }
                }
            }
        }
    } else {
        printf("Intel FW: Unknown img_type=0x%02X; letting BTstack proceed.\n", img_type);
    }

    WinUsb_Free(winusb);
    CloseHandle(hDev);
    if (img_type == INTEL_IMG_BOOTLOADER && result == 0) {
        Sleep(150);
    }
    return result;
}
