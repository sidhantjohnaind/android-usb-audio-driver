#ifndef UAC_CONTROL_H
#define UAC_CONTROL_H

#include "uac_defs.h"
#include "uac_parser.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Claims the audio streaming and control interfaces, detaching any kernel driver.
 * @param fd Native USB device file descriptor from UsbDeviceConnection.getFileDescriptor().
 * @param interface_num Interface index to claim.
 * @return 0 on success, negative error code on failure.
 */
int uac_claim_interface(int fd, uint8_t interface_num);

/**
 * Releases a claimed USB interface.
 */
int uac_release_interface(int fd, uint8_t interface_num);

/**
 * Reconnects the kernel driver to a USB interface using USBDEVFS_CONNECT.
 */
int uac_connect_interface(int fd, uint8_t interface_num);

/**
 * Sends a USB bus reset to trigger full kernel re-enumeration and ALSA probe.
 */
int uac_reset_device(int fd);

/**
 * Reconnects the parsed AudioStreaming and AudioControl interfaces to snd-usb-audio.
 */
int uac_reset_device_for_dev(int fd, const uac_device_info_t *dev);

/**
 * Clears halt condition on a USB endpoint (USBDEVFS_CLEAR_HALT).
 * Use on endpoint 0x00 to clear stale xHCI control pipe state.
 */
int uac_clear_halt(int fd, uint8_t endpoint);

/**
 * Switches the alternate setting of an interface.
 * Alt 0 is typically zero-bandwidth / idle.
 * Alt 1+ activates audio streaming.
 */
int uac_set_interface_alt(int fd, uint8_t interface_num, uint8_t alt_setting);

/**
 * Sends a raw USB control transfer via USBFS ioctl.
 */
int uac_control_transfer(
    int fd,
    uint8_t request_type,
    uint8_t request,
    uint16_t value,
    uint16_t index,
    void *data,
    uint16_t length,
    uint32_t timeout_ms);

/**
 * Configures the hardware DAC clock directly to the requested sample rate.
 * - For UAC 1.0: Targets the Isochronous OUT endpoint with SAMPLING_FREQ_CONTROL.
 * - For UAC 2.0: Targets the Clock Source entity with CS_SAM_FREQ_CONTROL.
 * @return 0 on success, negative error code on failure.
 */
int uac_set_sample_rate(
    int fd,
    const uac_device_info_t *dev,
    const uac_alt_setting_t *alt,
    uint32_t sample_rate);

/**
 * Resets the DAC hardware clock to a specific native rate (e.g. 192,000 Hz or 48,000 Hz)
 * so Android shared audio routes smoothly without clock mismatch.
 */
int uac_reset_clock_to_rate(int fd, const uac_device_info_t *dev, uint32_t sample_rate);

/**
 * Resets the DAC hardware clock to native rate (default 192,000 Hz or 48,000 Hz).
 */
int uac_reset_clock_to_native(int fd, const uac_device_info_t *dev);

/**
 * Verifies that the DAC hardware has locked onto the target sample rate.
 */
int uac_get_cur_sample_rate(
    int fd,
    const uac_device_info_t *dev,
    const uac_alt_setting_t *alt,
    uint32_t *out_rate);

/**
 * Queries the hardware volume range (in 1/256 dB) from the DAC Feature Unit.
 * @param out_min_db Output minimum dB (e.g. -24576 for -96dB).
 * @param out_max_db Output maximum dB (e.g. 0 for 0dB).
 * @param out_res_db Output resolution dB (e.g. 256 for 1dB step).
 * @return 0 on success, negative error code on failure.
 */
int uac_get_hardware_volume_range(
    int fd,
    const uac_device_info_t *dev,
    int16_t *out_min_db,
    int16_t *out_max_db,
    int16_t *out_res_db);

/**
 * Sets hardware volume if a Feature Unit is present (0.0f = mute, 1.0f = 0dB max).
 */
int uac_set_hardware_volume(
    int fd,
    const uac_device_info_t *dev,
    float volume_0_to_1);

/**
 * Explicitly sets or clears hardware mute on the DAC Feature Unit (Ch 0 Master, Ch 1 Left, Ch 2 Right).
 * @param mute true = muted, false = unmuted.
 */
int uac_set_hardware_mute(
    int fd,
    const uac_device_info_t *dev,
    bool mute);

/**
 * Reads back the current hardware volume (in 1/256 dB) from the DAC Feature Unit.
 * @param out_cur_db Output current volume in dB.
 * @return 0 on success, negative error code on failure.
 */
int uac_get_hardware_volume(
    int fd,
    const uac_device_info_t *dev,
    int16_t *out_cur_db);

/**
 * Queries supported sample rate ranges dynamically from UAC 2.0 Clock Source entity.
 * Uses UAC2_CS_RANGE on CS_SAM_FREQ_CONTROL.
 * @return 0 on success, negative error code on failure.
 */
int uac2_query_sample_rate_ranges(
    int fd,
    const uac_device_info_t *dev,
    uint8_t clock_id,
    uint32_t *out_rates,
    uint8_t max_rates,
    uint8_t *out_num_rates,
    bool *out_is_continuous,
    uint32_t *out_min_rate,
    uint32_t *out_max_rate);

#ifdef __cplusplus
}
#endif

#endif /* UAC_CONTROL_H */

