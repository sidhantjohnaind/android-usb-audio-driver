#ifndef UAC_DEFS_H
#define UAC_DEFS_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================= */
/* USB Standard Definitions                                                  */
/* ========================================================================= */

#define USB_CLASS_AUDIO                 0x01
#define USB_SUBCLASS_AUDIOCONTROL       0x01
#define USB_SUBCLASS_AUDIOSTREAMING     0x02
#define USB_SUBCLASS_MIDISTREAMING      0x03

#define UAC_VERSION_1                   0x00
#define UAC_VERSION_2                   0x20

/* Descriptor Types */
#define USB_DT_DEVICE                   0x01
#define USB_DT_CONFIG                   0x02
#define USB_DT_STRING                   0x03
#define USB_DT_INTERFACE                0x04
#define USB_DT_ENDPOINT                 0x05
#define USB_DT_CS_INTERFACE             0x24
#define USB_DT_CS_ENDPOINT              0x25

/* Endpoint Attributes */
#define USB_ENDPOINT_SYNCTYPE_MASK      0x0C
#define USB_ENDPOINT_SYNC_NONE          0x00
#define USB_ENDPOINT_SYNC_ASYNC         0x04
#define USB_ENDPOINT_SYNC_ADAPTIVE      0x08
#define USB_ENDPOINT_SYNC_SYNC          0x0C

#define USB_ENDPOINT_USAGE_MASK         0x30
#define USB_ENDPOINT_USAGE_DATA         0x00
#define USB_ENDPOINT_USAGE_FEEDBACK     0x10
#define USB_ENDPOINT_USAGE_IMPLICIT_FB  0x20

/* Endpoint Directions */
#define USB_DIR_OUT                     0x00
#define USB_DIR_IN                      0x80

/* Standard Request Types */
#define USB_TYPE_STANDARD               (0x00 << 5)
#define USB_TYPE_CLASS                  (0x01 << 5)
#define USB_TYPE_VENDOR                 (0x02 << 5)

#define USB_RECIP_DEVICE                0x00
#define USB_RECIP_INTERFACE             0x01
#define USB_RECIP_ENDPOINT              0x02
#define USB_RECIP_OTHER                 0x03
#define USB_RECIP_MASK                  0x1F

/* Standard Device Requests */
#define USB_REQ_GET_STATUS              0x00
#define USB_REQ_CLEAR_FEATURE           0x01
#define USB_REQ_SET_FEATURE             0x03
#define USB_REQ_SET_ADDRESS             0x05
#define USB_REQ_GET_DESCRIPTOR          0x06
#define USB_REQ_SET_DESCRIPTOR          0x07
#define USB_REQ_GET_CONFIGURATION       0x08
#define USB_REQ_SET_CONFIGURATION       0x09
#define USB_REQ_GET_INTERFACE           0x0A
#define USB_REQ_SET_INTERFACE           0x0B

/* ========================================================================= */
/* UAC 1.0 Subtypes and Requests                                             */
/* ========================================================================= */

/* Audio Control Interface Subtypes (UAC 1.0) */
#define UAC1_AC_HEADER                  0x01
#define UAC1_AC_INPUT_TERMINAL          0x02
#define UAC1_AC_OUTPUT_TERMINAL         0x03
#define UAC1_AC_MIXER_UNIT              0x04
#define UAC1_AC_SELECTOR_UNIT           0x05
#define UAC1_AC_FEATURE_UNIT            0x06
#define UAC1_AC_PROCESSING_UNIT         0x07
#define UAC1_AC_EXTENSION_UNIT          0x08

/* Audio Streaming Interface Subtypes (UAC 1.0) */
#define UAC1_AS_GENERAL                 0x01
#define UAC1_AS_FORMAT_TYPE             0x02
#define UAC1_AS_FORMAT_SPECIFIC         0x03

/* Class-Specific Request Codes (UAC 1.0) */
#define UAC1_SET_CUR                    0x01
#define UAC1_GET_CUR                    0x81
#define UAC1_SET_MIN                    0x02
#define UAC1_GET_MIN                    0x82
#define UAC1_SET_MAX                    0x03
#define UAC1_GET_MAX                    0x83
#define UAC1_SET_RES                    0x04
#define UAC1_GET_RES                    0x84

/* UAC 1.0 Control Selectors */
#define UAC1_EP_CONTROL_SAMPLING_FREQ   0x01
#define UAC1_FU_CONTROL_MUTE            0x01
#define UAC1_FU_CONTROL_VOLUME          0x02

/* ========================================================================= */
/* UAC 2.0 Subtypes and Requests                                             */
/* ========================================================================= */

/* Audio Control Interface Subtypes (UAC 2.0) */
#define UAC2_AC_HEADER                  0x01
#define UAC2_AC_INPUT_TERMINAL          0x02
#define UAC2_AC_OUTPUT_TERMINAL         0x03
#define UAC2_AC_MIXER_UNIT              0x04
#define UAC2_AC_SELECTOR_UNIT           0x05
#define UAC2_AC_FEATURE_UNIT            0x06
#define UAC2_AC_EFFECT_UNIT             0x07
#define UAC2_AC_PROCESSING_UNIT         0x08
#define UAC2_AC_EXTENSION_UNIT          0x09
#define UAC2_AC_CLOCK_SOURCE            0x0A
#define UAC2_AC_CLOCK_SELECTOR          0x0B
#define UAC2_AC_CLOCK_MULTIPLIER        0x0C
#define UAC2_AC_SAMPLE_RATE_CONVERTER   0x0D

/* Audio Streaming Interface Subtypes (UAC 2.0) */
#define UAC2_AS_GENERAL                 0x01
#define UAC2_AS_FORMAT_TYPE             0x02
#define UAC2_AS_ENCODER                 0x03
#define UAC2_AS_DECODER                 0x04

/* Class-Specific Request Codes (UAC 2.0) */
#define UAC2_CS_CUR                     0x01
#define UAC2_CS_RANGE                   0x02
#define UAC2_CS_MEM                     0x03

/* Clock Source Control Selectors (UAC 2.0) */
#define UAC2_CS_CONTROL_SAM_FREQ        0x01
#define UAC2_CS_CONTROL_CLOCK_VALID     0x02

/* Feature Unit Control Selectors (UAC 2.0) */
#define UAC2_FU_CONTROL_MUTE            0x01
#define UAC2_FU_CONTROL_VOLUME          0x02

/* Format Types */
#define UAC_FORMAT_TYPE_I               0x01
#define UAC_FORMAT_TYPE_II              0x02
#define UAC_FORMAT_TYPE_III             0x03

/* Format Type I formats */
#define UAC1_FORMAT_TYPE_I_PCM          0x0001
#define UAC1_FORMAT_TYPE_I_PCM8         0x0002
#define UAC1_FORMAT_TYPE_I_IEEE_FLOAT   0x0003
#define UAC1_FORMAT_TYPE_I_ALAW         0x0004
#define UAC1_FORMAT_TYPE_I_MULAW        0x0005

#define UAC2_FORMAT_TYPE_I_PCM          (1U << 0)
#define UAC2_FORMAT_TYPE_I_PCM8         (1U << 1)
#define UAC2_FORMAT_TYPE_I_IEEE_FLOAT   (1U << 2)
#define UAC2_FORMAT_TYPE_I_RAW_DSD      (1U << 31)

/* Terminal Types */
#define UAC_TERMINAL_USB_STREAMING      0x0101
#define UAC_OUTPUT_TERMINAL_SPEAKER     0x0301
#define UAC_OUTPUT_TERMINAL_HEADPHONES  0x0302
#define UAC_OUTPUT_TERMINAL_LINE_OUT    0x0603

/* ========================================================================= */
/* Linux USBFS Definitions (Standard Kernel /dev/bus/usb ioctls)             */
/* ========================================================================= */

#if defined(__linux__) || defined(__ANDROID__)
  #include <linux/usbdevice_fs.h>
  #include <sys/ioctl.h>
#else
  /* Emulation / fallback types for non-Linux host compiling and testing (natural alignment) */
  struct usbdevfs_ctrltransfer {
      uint8_t  bRequestType;
      uint8_t  bRequest;
      uint16_t wValue;
      uint16_t wIndex;
      uint16_t wLength;
      uint32_t timeout;
      void    *data;
  };

  struct usbdevfs_setinterface {
      unsigned int interface;
      unsigned int altsetting;
  };

  struct usbdevfs_iso_packet_desc {
      unsigned int length;
      unsigned int actual_length;
      unsigned int status;
  };

  struct usbdevfs_urb {
      unsigned char type;
      unsigned char endpoint;
      int status;
      unsigned int flags;
      void *buffer;
      int buffer_length;
      int actual_length;
      int start_frame;
      union {
          int number_of_packets;
          unsigned int stream_id;
      };
      int error_count;
      unsigned int signr;
      void *usercontext;
      struct usbdevfs_iso_packet_desc iso_frame_desc[0];
  };

  struct usbdevfs_ioctl {
      int   ifno;
      int   ioctl_code;
      void *data;
  };

  struct usbdevfs_disconnect_claim {
      unsigned int interface;
      unsigned int flags;
      char driver[256];
  };

  #define USBDEVFS_URB_TYPE_ISO         0
  #define USBDEVFS_URB_TYPE_INTERRUPT   1
  #define USBDEVFS_URB_TYPE_CONTROL     2
  #define USBDEVFS_URB_TYPE_BULK        3

  #define USBDEVFS_URB_ISO_ASAP         0x02

  #define USBDEVFS_CONTROL              0xC0185500
  #define USBDEVFS_SETINTERFACE         0x80085504
  #define USBDEVFS_SETCONFIGURATION     0x80045505
  #define USBDEVFS_CLAIMINTERFACE       0x8004550F
  #define USBDEVFS_RELEASEINTERFACE     0x80045510
  #define USBDEVFS_SUBMITURB            0x8038550A
  #define USBDEVFS_DISCARDURB           0x0000550B
  #define USBDEVFS_REAPURB              0x4008550C
  #define USBDEVFS_REAPURBNDELAY        0x4008550D
  #define USBDEVFS_DISCONNECT           0x00005516
  #define USBDEVFS_CONNECT              0x00005517
  #define USBDEVFS_IOCTL                0xC0105512
  #define USBDEVFS_DISCONNECT_CLAIM     0x8108551B
#endif

#ifdef __cplusplus
}
#endif

#endif /* UAC_DEFS_H */
