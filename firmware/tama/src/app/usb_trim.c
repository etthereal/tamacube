// The USB drive ("Load files via USB", usbdrive.cpp) needs only TinyUSB's mass-storage part, but the prebuilt TinyUSB of the ESP32
// Arduino core lists every class it was built with in its driver tables (usbd.c, tusb.c): network, firmware update, audio, video, MIDI,
// vendor, HID and the whole host side. Linking the drive pulled all of them in, about 30 KB of internal RAM in their buffers whether or
// not the drive is ever used (measured 27 November: the Tama-Go's lowest free internal RAM fell from about 68 KB to 35 KB).
//
// These stand-ins answer for those classes, so the linker has no reason to take them from the library. Only the drive's interface is
// offered to the PC, so each stand-in only ever gets "start", "reset" and "is this interface yours?" (no: 0); the rest is never reached.
// If a later core calls into one of these classes from elsewhere, the link fails with a duplicate symbol and this file needs updating.
#ifndef TAMA_APP_MEETS  // (the Meets / On app has no USB drive)

#include <stdbool.h>
#include <stdint.h>

#define TRIM_DEVICE_CLASS(p)                                                                                   \
  void p##_init(void) {}                                                                                      \
  bool p##_deinit(void) { return true; }                                                                      \
  void p##_reset(uint8_t rhport) { (void)rhport; }                                                            \
  uint16_t p##_open(uint8_t rhport, const void *desc, uint16_t max_len) {                                     \
    (void)rhport; (void)desc; (void)max_len;                                                                  \
    return 0;                                                                                                 \
  }                                                                                                           \
  bool p##_control_xfer_cb(uint8_t rhport, uint8_t stage, const void *request) {                              \
    (void)rhport; (void)stage; (void)request;                                                                 \
    return false;                                                                                             \
  }

#define TRIM_XFER(p)                                                                                           \
  bool p##_xfer_cb(uint8_t rhport, uint8_t ep_addr, int result, uint32_t xferred_bytes) {                      \
    (void)rhport; (void)ep_addr; (void)result; (void)xferred_bytes;                                           \
    return false;                                                                                             \
  }

TRIM_DEVICE_CLASS(netd)  // network (NCM): 6.4 KB
TRIM_XFER(netd)
TRIM_DEVICE_CLASS(dfu_moded)  // firmware update: 4 KB
TRIM_DEVICE_CLASS(dfu_rtd)
TRIM_DEVICE_CLASS(audiod)  // audio: 6.2 KB
TRIM_XFER(audiod)
void audiod_sof_isr(uint8_t rhport, uint32_t frame_count) { (void)rhport; (void)frame_count; }
bool audiod_xfer_isr(uint8_t rhport, uint8_t ep_addr, int result, uint32_t xferred_bytes) {
  (void)rhport; (void)ep_addr; (void)result; (void)xferred_bytes;
  return false;
}
TRIM_DEVICE_CLASS(videod)
TRIM_XFER(videod)
TRIM_DEVICE_CLASS(midid)
TRIM_XFER(midid)
TRIM_DEVICE_CLASS(vendord)
TRIM_XFER(vendord)
TRIM_DEVICE_CLASS(hidd)
TRIM_XFER(hidd)

// The host side (the board is never a USB host here): its stack and its class drivers, about 6 KB.
bool tuh_inited(void) { return false; }
bool tuh_rhport_init(uint8_t rhport, const void *rh_init) { (void)rhport; (void)rh_init; return false; }
bool tuh_deinit(uint8_t rhport) { (void)rhport; return true; }
bool usbh_edpt_claim(uint8_t dev_addr, uint8_t ep_addr) { (void)dev_addr; (void)ep_addr; return false; }
bool usbh_edpt_release(uint8_t dev_addr, uint8_t ep_addr) { (void)dev_addr; (void)ep_addr; return false; }
bool usbh_edpt_xfer_with_callback(uint8_t dev_addr, uint8_t ep_addr, uint8_t *buffer, uint16_t total_bytes, void *complete_cb,
                                  uintptr_t user_data) {
  (void)dev_addr; (void)ep_addr; (void)buffer; (void)total_bytes; (void)complete_cb; (void)user_data;
  return false;
}
void hcd_int_handler(uint8_t rhport, bool in_isr) { (void)rhport; (void)in_isr; }

#endif  // TAMA_APP_MEETS
