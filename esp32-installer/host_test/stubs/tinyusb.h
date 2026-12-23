#ifndef ER6_TEST_TINYUSB_H
#define ER6_TEST_TINYUSB_H
#include <stdint.h>
#include "esp_err.h"
typedef struct { uint8_t bLength; uint8_t bDescriptorType; uint16_t bcdUSB; uint8_t bDeviceClass; uint8_t bDeviceSubClass; uint8_t bDeviceProtocol; uint8_t bMaxPacketSize0; uint16_t idVendor; uint16_t idProduct; uint16_t bcdDevice; uint8_t iManufacturer; uint8_t iProduct; uint8_t iSerialNumber; uint8_t bNumConfigurations; } tusb_desc_device_t;
#define TUSB_DESC_DEVICE 1
#define TUSB_DESC_STRING 3
#define TUSB_CLASS_MISC 0xef
#define MISC_SUBCLASS_COMMON 0x02
#define MISC_PROTOCOL_IAD 0x01
typedef struct { struct { const tusb_desc_device_t *device; const char **string; int string_count; } descriptor; } tinyusb_config_t;
esp_err_t tinyusb_driver_install(const tinyusb_config_t *cfg);
#endif
