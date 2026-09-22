#include "uac_control.h"
#include <string.h>
#include <stdio.h>
#include <errno.h>

#if defined(__linux__) || defined(__ANDROID__)
  #include <sys/ioctl.h>
  #include <unistd.h>
  #define HAS_USBFS_IOCTL 1
#else
  #define HAS_USBFS_IOCTL 0
  #if defined(_WIN32)
    #include <windows.h>
    #define usleep(us) Sleep((DWORD)((us) / 1000 ? (us) / 1000 : 1))
  #endif
#endif

#if defined(__ANDROID__)
  #include <android/log.h>
  #define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "BitPerfectDriver", __VA_ARGS__)
  #define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "BitPerfectDriver", __VA_ARGS__)
  #define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "BitPerfectDriver", __VA_ARGS__)
#else
  #define LOGI(...) do {} while (0)
  #define LOGW(...) do {} while (0)
  #define LOGE(...) do {} while (0)
#endif

int uac_control_transfer(
    int fd,
    uint8_t request_type,
    uint8_t request,
    uint16_t value,
    uint16_t index,
    void *data,
    uint16_t length,
    uint32_t timeout_ms) {

    if (fd < 0) return -1;

#if HAS_USBFS_IOCTL
    struct usbdevfs_ctrltransfer ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    ctrl.bRequestType = request_type;
    ctrl.bRequest     = request;
    ctrl.wValue       = value;
    ctrl.wIndex       = index;
    ctrl.wLength      = length;
    ctrl.timeout      = timeout_ms ? timeout_ms : 500;
    ctrl.data         = data;

    int ret = ioctl(fd, USBDEVFS_CONTROL, &ctrl);
    if (ret < 0) {
        return -errno;
    }
    return ret;
#else
    (void)request_type; (void)request; (void)value; (void)index;
    (void)data; (void)length; (void)timeout_ms;
    /* Host simulation */
    return length;
#endif
}

/* Forward declaration */
static int uac2_set_clock_sample_rate(
    int fd,
    uint8_t clock_id,
    uint8_t as_if,
    uint8_t ac_if,
    uint32_t sample_rate);

int uac_reset_clock_to_rate(int fd, const uac_device_info_t *dev, uint32_t sample_rate) {
    if (!dev || fd < 0 || sample_rate == 0) return -1;

    LOGI("uac_reset_clock_to_rate: resetting DAC clock to %u Hz for Android OS", sample_rate);
    if (dev->uac_version == UAC_VERSION_2) {
        uint8_t clock_id = dev->primary_clock_id;
        if (clock_id == 0 && dev->num_clock_sources > 0) {
            clock_id = dev->clock_sources[0].clock_id;
        }
        if (clock_id != 0) {
            uint8_t as_if = dev->as_interface_num ? dev->as_interface_num : 1;
            uint8_t ac_if = dev->ac_interface_num;
            return uac2_set_clock_sample_rate(fd, clock_id, as_if, ac_if, sample_rate);
        }
    }

    const uac_alt_setting_t *alt = (dev->num_alt_settings > 0) ? &dev->alt_settings[0] : NULL;
    if (alt) {
        return uac_set_sample_rate(fd, dev, alt, sample_rate);
    }
    return -1;
}

int uac_reset_clock_to_native(int fd, const uac_device_info_t *dev) {
    return uac_reset_clock_to_rate(fd, dev, 192000);
}

int uac_claim_interface(int fd, uint8_t interface_num) {
    if (fd < 0) return -1;

#if HAS_USBFS_IOCTL
#ifndef USBDEVFS_DISCONNECT_CLAIM_EXCEPT_DRIVER
#define USBDEVFS_DISCONNECT_CLAIM_EXCEPT_DRIVER 0x02
#endif
    /* Atomically disconnect kernel driver (snd-usb-audio) and claim via usbfs */
    struct usbdevfs_disconnect_claim dc;
    memset(&dc, 0, sizeof(dc));
    dc.interface = interface_num;
    dc.flags = USBDEVFS_DISCONNECT_CLAIM_EXCEPT_DRIVER;
    strncpy(dc.driver, "usbfs", sizeof(dc.driver) - 1);
    int dc_ret = ioctl(fd, USBDEVFS_DISCONNECT_CLAIM, &dc);
    LOGI("uac_claim_interface: USBDEVFS_DISCONNECT_CLAIM iface %u ret=%d (errno=%d: %s)",
         interface_num, dc_ret, errno, strerror(errno));

    if (dc_ret < 0) {
        unsigned int iface = interface_num;
        int ret = ioctl(fd, USBDEVFS_CLAIMINTERFACE, &iface);
        LOGI("uac_claim_interface: USBDEVFS_CLAIMINTERFACE fallback iface %u ret=%d (errno=%d: %s)",
             interface_num, ret, errno, strerror(errno));
        if (ret < 0) {
            return -errno;
        }
    }
    return 0;
#else
    (void)interface_num;
    return 0;
#endif
}

int uac_release_interface(int fd, uint8_t interface_num) {
    if (fd < 0) return -1;

#if HAS_USBFS_IOCTL
    unsigned int iface = interface_num;
    int ret = ioctl(fd, USBDEVFS_RELEASEINTERFACE, &iface);
    LOGI("uac_release_interface: iface %u ret=%d (errno=%d: %s)", interface_num, ret, errno, strerror(errno));
    if (ret < 0) {
        return -errno;
    }
    return 0;
#else
    (void)interface_num;
    return 0;
#endif
}

int uac_connect_interface(int fd, uint8_t interface_num) {
    if (fd < 0) return -1;

#if HAS_USBFS_IOCTL
    struct usbdevfs_ioctl cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.ifno = interface_num;
    cmd.ioctl_code = USBDEVFS_CONNECT;
    cmd.data = NULL;
    int ret = ioctl(fd, USBDEVFS_IOCTL, &cmd);
    LOGI("uac_connect_interface: USBDEVFS_IOCTL CONNECT iface %u ret=%d (errno=%d: %s)",
         interface_num, ret, errno, strerror(errno));
    if (ret < 0) {
        if (errno == EBUSY) {
            LOGI("uac_connect_interface: iface %u driver already attached (EBUSY), OK", interface_num);
            return 0;
        }
        return -errno;
    }
    return 0;
#else
    (void)interface_num;
    return 0;
#endif
}

int uac_reset_device(int fd) {
    if (fd < 0) return -1;

#if HAS_USBFS_IOCTL
    /* On Android USB-C OTG ports, invoking USBDEVFS_RESET from unprivileged user-space
     * invalidates the usbfs fd with ENODEV and can cause Samsung Type-C CC logic to drop VBUS.
     * Instead, we safely re-connect both audio interfaces to snd-usb-audio. */
    uac_connect_interface(fd, 1);
    uac_connect_interface(fd, 0);
    LOGI("uac_reset_device: safe reconnect of interfaces completed on fd=%d", fd);
    return 0;
#else
    return 0;
#endif
}

int uac_clear_halt(int fd, uint8_t endpoint) {
    if (fd < 0) return -1;
    if (endpoint == 0) return 0; /* Control EP0 stalls are cleared by next SETUP packet; CLEAR_HALT ioctl returns ENOENT */

#if HAS_USBFS_IOCTL
    unsigned int ep = endpoint;
    int ret = ioctl(fd, USBDEVFS_CLEAR_HALT, &ep);
    LOGI("uac_clear_halt: ep=0x%02x ret=%d (errno=%d: %s)", endpoint, ret, errno, strerror(errno));
    if (ret < 0) {
        return -errno;
    }
    return 0;
#else
    (void)endpoint;
    return 0;
#endif
}

int uac_set_interface_alt(int fd, uint8_t interface_num, uint8_t alt_setting) {
    if (fd < 0) return -1;

#if HAS_USBFS_IOCTL
    struct usbdevfs_setinterface setif;
    setif.interface = interface_num;
    setif.altsetting = alt_setting;

    int ret = ioctl(fd, USBDEVFS_SETINTERFACE, &setif);
    LOGI("uac_set_interface_alt: iface %u alt %u ret=%d (errno=%d: %s)",
         interface_num, alt_setting, ret, errno, strerror(errno));
    if (ret < 0) {
        uac_clear_halt(fd, 0);
        return -errno;
    }
    return 0;
#else
    (void)interface_num; (void)alt_setting;
    return 0;
#endif
}

static int uac2_get_clock_sample_rate(
    int fd,
    uint8_t clock_id,
    uint8_t as_if,
    uint8_t ac_if,
    uint32_t *out_rate) {

    uint16_t wValue = (UAC2_CS_CONTROL_SAM_FREQ << 8);
    uint8_t cur_freq[4] = {0};
    int ret = -1;

    /* Strategy 1: RECIP_INTERFACE with ac_if (Standard UAC2 Spec section 5.2.5.1) */
    uint16_t wIndex = ((uint16_t)clock_id << 8) | ac_if;
    ret = uac_control_transfer(
        fd,
        USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE,
        UAC2_CS_CUR,
        wValue,
        wIndex,
        cur_freq,
        sizeof(cur_freq),
        500
    );
    if (ret == (int)sizeof(cur_freq)) {
        *out_rate = (uint32_t)(cur_freq[0] | ((uint32_t)cur_freq[1] << 8) |
                              ((uint32_t)cur_freq[2] << 16) | ((uint32_t)cur_freq[3] << 24));
        LOGI("uac2_get_clock: success with RECIP_INTERFACE ac_if=%u -> %u Hz", ac_if, *out_rate);
        return 0;
    }
    uac_clear_halt(fd, 0);

    /* Strategy 2: RECIP_INTERFACE with as_if */
    wIndex = ((uint16_t)clock_id << 8) | as_if;
    ret = uac_control_transfer(
        fd,
        USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE,
        UAC2_CS_CUR,
        wValue,
        wIndex,
        cur_freq,
        sizeof(cur_freq),
        500
    );
    if (ret == (int)sizeof(cur_freq)) {
        *out_rate = (uint32_t)(cur_freq[0] | ((uint32_t)cur_freq[1] << 8) |
                              ((uint32_t)cur_freq[2] << 16) | ((uint32_t)cur_freq[3] << 24));
        LOGI("uac2_get_clock: success with RECIP_INTERFACE as_if=%u -> %u Hz", as_if, *out_rate);
        return 0;
    }
    uac_clear_halt(fd, 0);

    LOGW("uac2_get_clock: GET_CUR failed (ret=%d, errno=%d: %s)", ret, errno, strerror(errno));
    return -1;
}

static int uac2_set_clock_sample_rate(
    int fd,
    uint8_t clock_id,
    uint8_t as_if,
    uint8_t ac_if,
    uint32_t sample_rate) {

    uint16_t wValue = (UAC2_CS_CONTROL_SAM_FREQ << 8);
    uint8_t data[4];
    data[0] = (uint8_t)(sample_rate & 0xFF);
    data[1] = (uint8_t)((sample_rate >> 8) & 0xFF);
    data[2] = (uint8_t)((sample_rate >> 16) & 0xFF);
    data[3] = (uint8_t)((sample_rate >> 24) & 0xFF);
    int ret = -1;

    /* Strategy 1: RECIP_INTERFACE with ac_if (Standard UAC2 spec section 5.2.5.1) */
    uint16_t wIndex = ((uint16_t)clock_id << 8) | ac_if;
    ret = uac_control_transfer(
        fd,
        USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE,
        UAC2_CS_CUR,
        wValue,
        wIndex,
        data,
        sizeof(data),
        500
    );
    if (ret >= 0) {
        LOGI("uac2_set_clock: success with RECIP_INTERFACE ac_if=%u (ret=%d)", ac_if, ret);
        return 0;
    }
    uac_clear_halt(fd, 0);

    /* Strategy 2: RECIP_INTERFACE using as_if */
    wIndex = ((uint16_t)clock_id << 8) | as_if;
    ret = uac_control_transfer(
        fd,
        USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE,
        UAC2_CS_CUR,
        wValue,
        wIndex,
        data,
        sizeof(data),
        500
    );
    if (ret >= 0) {
        LOGI("uac2_set_clock: success with RECIP_INTERFACE as_if=%u (ret=%d)", as_if, ret);
        return 0;
    }
    uac_clear_halt(fd, 0);

    LOGE("uac2_set_clock: SET_CUR failed (last ret=%d, errno=%d: %s)", ret, errno, strerror(errno));
    return -1;
}

int uac_set_sample_rate(
    int fd,
    const uac_device_info_t *dev,
    const uac_alt_setting_t *alt,
    uint32_t sample_rate) {

    if (!dev || !alt || fd < 0) return -1;

    if (dev->uac_version == UAC_VERSION_2) {
        /* UAC 2.0: Clock Source frequency control */
        uint8_t clock_id = (alt->clock_source_id != 0) ? alt->clock_source_id : dev->primary_clock_id;
        if (clock_id == 0 && dev->num_clock_sources > 0) {
            clock_id = dev->clock_sources[0].clock_id;
        }

        uint8_t as_if = alt->interface_num ? alt->interface_num : dev->as_interface_num;
        uint8_t ac_if = dev->ac_interface_num;

        LOGI("uac_set_sample_rate: UAC2 vid=0x%04x clock_id=%u, sample_rate=%u, as_if=%u, ac_if=%u",
             dev->vendor_id, clock_id, sample_rate, as_if, ac_if);

        if (clock_id == 0) {
            LOGI("uac_set_sample_rate: no clock source defined, skipping UAC2 clock rate set");
            return 0;
        }

        /* Query current rate first to see if it already matches target */
        uint32_t current_rate = 0;
        if (uac2_get_clock_sample_rate(fd, clock_id, as_if, ac_if, &current_rate) == 0) {
            LOGI("uac_set_sample_rate: current DAC clock rate is %u Hz (target %u Hz)", current_rate, sample_rate);
            if (current_rate == sample_rate) {
                LOGI("uac_set_sample_rate: current rate already matches target %u Hz, clock locked", sample_rate);
                return 0;
            }
        } else {
            uac_clear_halt(fd, 0);
        }

        int ret = uac2_set_clock_sample_rate(fd, clock_id, as_if, ac_if, sample_rate);
        if (ret != 0) {
            uac_clear_halt(fd, 0);
            LOGW("uac_set_sample_rate: clock setting unsupported or failed; cleared halt, proceeding with isochronous streaming");
        } else {
            LOGI("uac_set_sample_rate: clock set to %u Hz successfully", sample_rate);
        }
        return 0;
    } else {
        /* UAC 1.0: Endpoint sampling frequency control */
        uint8_t data[3];
        data[0] = (uint8_t)(sample_rate & 0xFF);
        data[1] = (uint8_t)((sample_rate >> 8) & 0xFF);
        data[2] = (uint8_t)((sample_rate >> 16) & 0xFF);

        uint16_t wIndex = alt->ep_out_addr;
        uint16_t wValue = (UAC1_EP_CONTROL_SAMPLING_FREQ << 8);

        int ret = uac_control_transfer(
            fd,
            USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_ENDPOINT,
            UAC1_SET_CUR,
            wValue,
            wIndex,
            data,
            sizeof(data),
            1000
        );

        if (ret < 0) {
            return ret;
        }
        return 0;
    }
}

int uac_get_cur_sample_rate(
    int fd,
    const uac_device_info_t *dev,
    const uac_alt_setting_t *alt,
    uint32_t *out_rate) {

    if (!dev || !alt || !out_rate || fd < 0) return -1;
    *out_rate = 0;

    if (dev->uac_version == UAC_VERSION_2) {
        uint8_t clock_id = (alt->clock_source_id != 0) ? alt->clock_source_id : dev->primary_clock_id;
        uint8_t data[4] = {0};
        uint16_t wIndex = ((uint16_t)clock_id << 8) | dev->ac_interface_num;
        uint16_t wValue = (UAC2_CS_CONTROL_SAM_FREQ << 8);

        int ret = uac_control_transfer(
            fd,
            USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE,
            UAC2_CS_CUR,
            wValue,
            wIndex,
            data,
            sizeof(data),
            1000
        );
        if (ret >= 0) {
            *out_rate = (uint32_t)(data[0] | ((uint32_t)data[1] << 8) |
                                  ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24));
            return 0;
        }
        return ret;
    } else {
        uint8_t data[3] = {0};
        uint16_t wIndex = alt->ep_out_addr;
        uint16_t wValue = (UAC1_EP_CONTROL_SAMPLING_FREQ << 8);

        int ret = uac_control_transfer(
            fd,
            USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_ENDPOINT,
            UAC1_GET_CUR,
            wValue,
            wIndex,
            data,
            sizeof(data),
            1000
        );
        if (ret >= 0) {
            *out_rate = (uint32_t)(data[0] | ((uint32_t)data[1] << 8) | ((uint32_t)data[2] << 16));
            return 0;
        }
        return ret;
    }
}

static int uac_feature_unit_transfer(
    int fd,
    uint8_t direction,
    uint8_t req,
    uint8_t fu_id,
    uint8_t as_if,
    uint8_t ac_if,
    uint16_t wValue,
    void *data,
    uint16_t length,
    unsigned int timeout_ms) {

    (void)as_if;
    /* Standard USB Audio Class specification: Feature Unit requests are directed
     * to the AudioControl interface (ac_if) with wIndex = (fu_id << 8) | ac_if.
     * We NEVER send RECIP_DEVICE as illegal device-directed class requests crash DAC endpoints.
     */
    uint16_t wIndex = ((uint16_t)fu_id << 8) | ac_if;
    int ret = uac_control_transfer(
        fd,
        direction | USB_TYPE_CLASS | USB_RECIP_INTERFACE,
        req,
        wValue,
        wIndex,
        data,
        length,
        timeout_ms ? timeout_ms : 500
    );
    return ret;
}

int uac_get_hardware_volume_range(
    int fd,
    const uac_device_info_t *dev,
    int16_t *out_min_db,
    int16_t *out_max_db,
    int16_t *out_res_db) {

    if (!dev || fd < 0) return -1;
    if (!out_min_db || !out_max_db || !out_res_db) return -1;

    /* Standard sensible defaults (-96.0 dB to 0.0 dB in 1.0 dB steps) */
    *out_min_db = (int16_t)(-96 * 256);
    *out_max_db = 0;
    *out_res_db = 256;

    if (!dev->has_volume_control || dev->feature_unit_id == 0) {
        return 0;
    }

    uint8_t as_if = dev->as_interface_num ? dev->as_interface_num : 1;
    uint8_t ac_if = dev->ac_interface_num;
    uint8_t fu_id = dev->feature_unit_id;

    if (dev->uac_version == UAC_VERSION_2) {
        /* UAC 2.0: RANGE request (0x02). Try Ch 1, Ch 2, Ch 0 */
        uint8_t range_buf[64] = {0};
        uint8_t channels[3] = {0x01, 0x02, 0x00};

        for (int i = 0; i < 3; ++i) {
            uint16_t wValue = (uint16_t)((UAC2_FU_CONTROL_VOLUME << 8) | channels[i]);
            int ret = uac_feature_unit_transfer(
                fd,
                USB_DIR_IN,
                UAC2_CS_RANGE,
                fu_id,
                as_if,
                ac_if,
                wValue,
                range_buf,
                sizeof(range_buf),
                500
            );
            if (ret >= 8) {
                uint16_t num_subranges = (uint16_t)(range_buf[0] | (range_buf[1] << 8));
                if (num_subranges >= 1) {
                    *out_min_db = (int16_t)(range_buf[2] | (range_buf[3] << 8));
                    *out_max_db = (int16_t)(range_buf[4] | (range_buf[5] << 8));
                    *out_res_db = (int16_t)(range_buf[6] | (range_buf[7] << 8));
                    LOGI("uac_get_hardware_volume_range: UAC2 parsed range: min=%d (%.2f dB), max=%d (%.2f dB), res=%d (%.2f dB)",
                         *out_min_db, *out_min_db / 256.0f,
                         *out_max_db, *out_max_db / 256.0f,
                         *out_res_db, *out_res_db / 256.0f);
                    return 0;
                }
            } else if (ret < 0) {
                uac_clear_halt(fd, 0);
            }
        }
        LOGI("uac_get_hardware_volume_range: UAC2 range query returned no subranges, using default -96dB to 0dB");
        return 0;
    } else {
        /* UAC 1.0: Try Master channel 0 first, then Channel 1 */
        uint8_t buf[2] = {0};
        uint8_t channels[2] = {0x00, 0x01};
        for (int i = 0; i < 2; ++i) {
            uint16_t wValue = (UAC1_FU_CONTROL_VOLUME << 8) | channels[i];
            int r_min = uac_feature_unit_transfer(fd, USB_DIR_IN, UAC1_GET_MIN, fu_id, as_if, ac_if, wValue, buf, 2, 500);
            if (r_min >= 2) {
                *out_min_db = (int16_t)(buf[0] | (buf[1] << 8));
                int r_max = uac_feature_unit_transfer(fd, USB_DIR_IN, UAC1_GET_MAX, fu_id, as_if, ac_if, wValue, buf, 2, 500);
                if (r_max >= 2) *out_max_db = (int16_t)(buf[0] | (buf[1] << 8));
                int r_res = uac_feature_unit_transfer(fd, USB_DIR_IN, UAC1_GET_RES, fu_id, as_if, ac_if, wValue, buf, 2, 500);
                if (r_res >= 2) *out_res_db = (int16_t)(buf[0] | (buf[1] << 8));
                LOGI("uac_get_hardware_volume_range: UAC1 range (ch=%u): min=%d, max=%d, res=%d",
                     channels[i], *out_min_db, *out_max_db, *out_res_db);
                return 0;
            }
            uac_clear_halt(fd, 0);
        }
        LOGI("uac_get_hardware_volume_range: UAC1 GET_MIN failed on ch0 and ch1, using default -96dB to 0dB");
        return 0;
    }
}

int uac_get_hardware_volume(
    int fd,
    const uac_device_info_t *dev,
    int16_t *out_cur_db) {

    if (!dev || fd < 0 || !dev->has_volume_control || dev->feature_unit_id == 0 || !out_cur_db) {
        return -1;
    }

    uint8_t as_if = dev->as_interface_num ? dev->as_interface_num : 1;
    uint8_t ac_if = dev->ac_interface_num;
    uint8_t fu_id = dev->feature_unit_id;
    uint8_t req = (dev->uac_version == UAC_VERSION_2) ? UAC2_CS_CUR : UAC1_GET_CUR;
    uint8_t data[2] = {0};

    uint8_t channels[3] = {0x01, 0x00, 0x02};
    for (int i = 0; i < 3; ++i) {
        uint16_t wValue = (uint16_t)((UAC2_FU_CONTROL_VOLUME << 8) | channels[i]);
        int ret = uac_feature_unit_transfer(
            fd,
            USB_DIR_IN,
            req,
            fu_id,
            as_if,
            ac_if,
            wValue,
            data,
            sizeof(data),
            500
        );
        if (ret >= 2) {
            *out_cur_db = (int16_t)(data[0] | (data[1] << 8));
            return 0;
        } else if (ret < 0) {
            uac_clear_halt(fd, 0);
        }
    }
    return -1;
}

static int set_hw_vol_raw(
    int fd,
    const uac_device_info_t *dev,
    int16_t vol_db) {

    uint8_t data[2];
    data[0] = (uint8_t)(vol_db & 0xFF);
    data[1] = (uint8_t)((vol_db >> 8) & 0xFF);

    uint8_t as_if = dev->as_interface_num ? dev->as_interface_num : 1;
    uint8_t ac_if = dev->ac_interface_num;
    uint8_t fu_id = dev->feature_unit_id;
    uint8_t req = (dev->uac_version == UAC_VERSION_2) ? UAC2_CS_CUR : UAC1_SET_CUR;

    uint16_t wValue_ch1 = (UAC1_FU_CONTROL_VOLUME << 8) | 0x01;
    uint16_t wValue_ch2 = (UAC1_FU_CONTROL_VOLUME << 8) | 0x02;
    uint16_t wValue_ch0 = (UAC1_FU_CONTROL_VOLUME << 8) | 0x00;

    int r0 = -1;
    int r1 = -1;
    int r2 = -1;

    bool has_master = dev->playback_fu.has_master_vol;
    bool has_stereo = dev->playback_fu.has_ch1_vol && dev->playback_fu.has_ch2_vol;

    if (has_master) {
        r0 = uac_feature_unit_transfer(fd, USB_DIR_OUT, req, fu_id, as_if, ac_if, wValue_ch0, data, sizeof(data), 500);
    }

    if (has_stereo || (!has_master && !has_stereo)) {
        r1 = uac_feature_unit_transfer(fd, USB_DIR_OUT, req, fu_id, as_if, ac_if, wValue_ch1, data, sizeof(data), 500);
        if (r1 >= 0) {
            r2 = uac_feature_unit_transfer(fd, USB_DIR_OUT, req, fu_id, as_if, ac_if, wValue_ch2, data, sizeof(data), 500);
        } else if (!has_master) {
            /* Fallback to Master channel */
            uac_clear_halt(fd, 0);
            r0 = uac_feature_unit_transfer(fd, USB_DIR_OUT, req, fu_id, as_if, ac_if, wValue_ch0, data, sizeof(data), 500);
        }
    }

    return (r0 >= 0 || r1 >= 0 || r2 >= 0) ? 0 : -1;
}

int uac_set_hardware_volume(
    int fd,
    const uac_device_info_t *dev,
    float volume_0_to_1) {

    if (!dev || fd < 0 || !dev->has_volume_control || dev->feature_unit_id == 0) {
        return 0;
    }
    if (volume_0_to_1 < 0.0f) volume_0_to_1 = 0.0f;
    if (volume_0_to_1 > 1.0f) volume_0_to_1 = 1.0f;

    /* Note: Do not touch hardware mute here. Mute and Volume are independent UAC controls;
     * calling mute here would undo intentional DAC muting during sample-rate or alt switches. */

    int16_t min_db = (int16_t)(-96 * 256);
    int16_t max_db = 0;
    int16_t res_db = 256;

    uac_get_hardware_volume_range(fd, dev, &min_db, &max_db, &res_db);

    int16_t target_db;
    if (volume_0_to_1 <= 0.001f) {
        target_db = min_db;
    } else if (volume_0_to_1 >= 0.999f) {
        target_db = max_db;
    } else {
        target_db = (int16_t)(min_db + (int32_t)((max_db - min_db) * volume_0_to_1));
        if (res_db > 0) {
            int16_t steps = (int16_t)((target_db - min_db) / res_db);
            target_db = (int16_t)(min_db + steps * res_db);
        }
    }

    /* Check current volume to determine if smooth ramping is needed */
    int16_t cur_db = 0;
    int cur_ret = uac_get_hardware_volume(fd, dev, &cur_db);

    int16_t step_size = (res_db > 0 && res_db <= 512) ? res_db : 256; /* 0.5 dB to 1.0 dB */
    int16_t diff = target_db - cur_db;
    if (diff < 0) diff = -diff;

    int ret = 0;
    /* If current volume is known and difference > 1.5 dB, ramp smoothly to prevent DC step pop */
    if (cur_ret == 0 && diff > (step_size * 3 / 2)) {
        int direction = (target_db > cur_db) ? 1 : -1;
        int16_t ramp_val = cur_db;
        int ramp_steps = 0;

        LOGI("uac_set_hardware_volume: ramping HW volume from %.2f dB to %.2f dB (step=%.2f dB)",
             cur_db / 256.0f, target_db / 256.0f, (direction * step_size) / 256.0f);

        while ((direction > 0 && ramp_val < target_db) || (direction < 0 && ramp_val > target_db)) {
            ramp_val += (int16_t)(direction * step_size);
            if ((direction > 0 && ramp_val > target_db) || (direction < 0 && ramp_val < target_db)) {
                ramp_val = target_db;
            }
            ret = set_hw_vol_raw(fd, dev, ramp_val);
            ramp_steps++;
            if (ramp_val != target_db) {
                usleep(250); /* 250 microsecond micro-step delay */
            }
        }
        LOGI("uac_set_hardware_volume: ramp completed in %d steps", ramp_steps);
    } else {
        ret = set_hw_vol_raw(fd, dev, target_db);
    }

    /* Verification read-back of current DAC volume register */
    int16_t readback_db = 0;
    int rb = uac_get_hardware_volume(fd, dev, &readback_db);

    LOGI("uac_set_hardware_volume: target_vol=%.2f target_db=%d (%.2f dB) | readback=%d (%.2f dB, ret=%d)",
         volume_0_to_1, target_db, target_db / 256.0f, readback_db, readback_db / 256.0f, rb);

    return ret;
}

int uac_set_hardware_mute(
    int fd,
    const uac_device_info_t *dev,
    bool mute) {

    if (!dev || fd < 0 || dev->feature_unit_id == 0) {
        return 0;
    }

    uint8_t data[1];
    data[0] = mute ? 1 : 0;

    uint8_t as_if = dev->as_interface_num ? dev->as_interface_num : 1;
    uint8_t ac_if = dev->ac_interface_num;
    uint8_t fu_id = dev->feature_unit_id;
    uint8_t req = (dev->uac_version == UAC_VERSION_2) ? UAC2_CS_CUR : UAC1_SET_CUR;

    /* Mute control: wValue = (FU_CONTROL_MUTE << 8) | channel */
    uint16_t wValue_ch0 = (UAC1_FU_CONTROL_MUTE << 8) | 0x00; /* Master */
    uint16_t wValue_ch1 = (UAC1_FU_CONTROL_MUTE << 8) | 0x01; /* Left */
    uint16_t wValue_ch2 = (UAC1_FU_CONTROL_MUTE << 8) | 0x02; /* Right */

    /* Try Master mute first (most standard) */
    int r0 = uac_feature_unit_transfer(fd, USB_DIR_OUT, req, fu_id, as_if, ac_if, wValue_ch0, data, sizeof(data), 500);
    int r1 = -1;
    int r2 = -1;
    if (r0 < 0) {
        uac_clear_halt(fd, 0);
        r1 = uac_feature_unit_transfer(fd, USB_DIR_OUT, req, fu_id, as_if, ac_if, wValue_ch1, data, sizeof(data), 500);
        r2 = uac_feature_unit_transfer(fd, USB_DIR_OUT, req, fu_id, as_if, ac_if, wValue_ch2, data, sizeof(data), 500);
    }

    LOGI("uac_set_hardware_mute: fu=%u mute=%d -> ch0=%d, ch1=%d, ch2=%d",
         fu_id, mute ? 1 : 0, r0, r1, r2);

    return (r0 >= 0 || r1 >= 0 || r2 >= 0) ? 0 : -1;
}

int uac2_query_sample_rate_ranges(
    int fd,
    const uac_device_info_t *dev,
    uint8_t clock_id,
    uint32_t *out_rates,
    uint8_t max_rates,
    uint8_t *out_num_rates,
    bool *out_is_continuous,
    uint32_t *out_min_rate,
    uint32_t *out_max_rate) {

    if (!dev || fd < 0 || !out_rates || !out_num_rates || !out_is_continuous || !out_min_rate || !out_max_rate) {
        return -1;
    }

    *out_num_rates = 0;
    *out_is_continuous = false;
    *out_min_rate = 0;
    *out_max_rate = 0;

    if (dev->uac_version != UAC_VERSION_2 || clock_id == 0) {
        return -1;
    }

    uint8_t range_buf[256] = {0};
    uint8_t as_if = dev->as_interface_num ? dev->as_interface_num : 1;
    uint8_t ac_if = dev->ac_interface_num;
    uint16_t wValue = (UAC2_CS_CONTROL_SAM_FREQ << 8);

    /* Strategy 1: RECIP_INTERFACE with ac_if (Standard UAC2 Spec section 5.2.5.1.1) */
    uint16_t wIndex = ((uint16_t)clock_id << 8) | ac_if;
    int ret = uac_control_transfer(
        fd,
        USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE,
        UAC2_CS_RANGE,
        wValue,
        wIndex,
        range_buf,
        sizeof(range_buf),
        500
    );

    /* Strategy 2: RECIP_INTERFACE with as_if */
    if (ret < 2) {
        uac_clear_halt(fd, 0);
        wIndex = ((uint16_t)clock_id << 8) | as_if;
        ret = uac_control_transfer(
            fd,
            USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE,
            UAC2_CS_RANGE,
            wValue,
            wIndex,
            range_buf,
            sizeof(range_buf),
            500
        );
    }

    if (ret < 2) {
        uac_clear_halt(fd, 0);
        LOGW("uac2_query_sample_rate_ranges: Clock ID %u range query failed (ret=%d)", clock_id, ret);
        return -1;
    }

    uint16_t num_subranges = (uint16_t)(range_buf[0] | ((uint16_t)range_buf[1] << 8));
    LOGI("uac2_query_sample_rate_ranges: Clock ID %u returned %u subranges (bytes=%d)", clock_id, num_subranges, ret);
    if (num_subranges == 0 || (size_t)(2 + num_subranges * 12) > (size_t)ret) {
        if (ret >= 14) {
            num_subranges = (uint16_t)((ret - 2) / 12);
        } else {
            return -1;
        }
    }

    uint8_t count = 0;
    uint32_t overall_min = 0xFFFFFFFF;
    uint32_t overall_max = 0;

    for (uint16_t i = 0; i < num_subranges && count < max_rates; ++i) {
        size_t off = 2 + i * 12;
        if (off + 12 > (size_t)ret) break;
        uint32_t dMin = (uint32_t)(range_buf[off]     | ((uint32_t)range_buf[off+1] << 8) |
                                  ((uint32_t)range_buf[off+2] << 16) | ((uint32_t)range_buf[off+3] << 24));
        uint32_t dMax = (uint32_t)(range_buf[off+4]   | ((uint32_t)range_buf[off+5] << 8) |
                                  ((uint32_t)range_buf[off+6] << 16) | ((uint32_t)range_buf[off+7] << 24));
        uint32_t dRes = (uint32_t)(range_buf[off+8]   | ((uint32_t)range_buf[off+9] << 8) |
                                  ((uint32_t)range_buf[off+10] << 16) | ((uint32_t)range_buf[off+11] << 24));

        LOGI("  subrange[%u]: min=%u, max=%u, res=%u", i, dMin, dMax, dRes);

        if (dMin < overall_min) overall_min = dMin;
        if (dMax > overall_max) overall_max = dMax;

        if (dMin == dMax || dRes == 0) {
            if (dMin >= 32000 && dMin <= 1536000) {
                bool exists = false;
                for (uint8_t k = 0; k < count; ++k) {
                    if (out_rates[k] == dMin) { exists = true; break; }
                }
                if (!exists && count < max_rates) {
                    out_rates[count++] = dMin;
                }
            }
        } else if (dMin < dMax && dRes == 1) {
            *out_is_continuous = true;
        } else if (dMin < dMax && dRes > 1) {
            for (uint64_t r = dMin; r <= dMax && count < max_rates; r += dRes) {
                uint32_t rate = (uint32_t)r;
                bool exists = false;
                for (uint8_t k = 0; k < count; ++k) {
                    if (out_rates[k] == rate) { exists = true; break; }
                }
                if (!exists && count < max_rates) {
                    out_rates[count++] = rate;
                }
            }
        }
    }

    if (overall_min <= overall_max && overall_min != 0xFFFFFFFF) {
        *out_min_rate = overall_min;
        *out_max_rate = overall_max;
    }

    if (*out_is_continuous) {
        static const uint32_t std_rates[] = {
            44100, 48000, 88200, 96000, 176400, 192000, 352800, 384000, 705600, 768000
        };
        for (size_t r = 0; r < sizeof(std_rates)/sizeof(std_rates[0]) && count < max_rates; ++r) {
            if (std_rates[r] >= *out_min_rate && std_rates[r] <= *out_max_rate) {
                bool exists = false;
                for (uint8_t k = 0; k < count; ++k) {
                    if (out_rates[k] == std_rates[r]) { exists = true; break; }
                }
                if (!exists && count < max_rates) {
                    out_rates[count++] = std_rates[r];
                }
            }
        }
    }

    *out_num_rates = count;
    LOGI("uac2_query_sample_rate_ranges: total discovered rates: %u (continuous=%d, min=%u, max=%u)",
         count, *out_is_continuous, *out_min_rate, *out_max_rate);
    return (count > 0 || *out_is_continuous) ? 0 : -1;
}

