#ifndef INTEL_FW_LOADER_H
#define INTEL_FW_LOADER_H

/*
 * Pre-boot Intel AX211 (VID 8087 / PID 0033) WinUSB Firmware Loader.
 *
 * Queries the controller via HCI_Intel_Read_Version (0xFC05 TLV):
 * - If operational firmware (img_type == 0x03) is already running, returns 0 immediately.
 * - If in bootloader mode (img_type == 0x01, e.g. after cold boot), locates
 *   ibt-0040-0041.sfi and ibt-0040-0041.ddc in fw_dir / <exeDir> / <exeDir>\firmware,
 *   uploads the signed firmware to volatile SRAM via 0xFC09, resets (0xFC01),
 *   applies DDC parameters (0xFC8B), and closes the WinUSB handle so BTstack can open it.
 *
 * Returns 0 on success (or if no bootloader upload was needed), non-zero on error.
 */
int intel_fw_loader_run(const char *fw_dir);

#endif
