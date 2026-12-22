#pragma once

// Android hands an app its USB devices as file descriptors (UsbManager's
// openDevice()); /dev/bus/usb is out of reach. librtlsdr, though, can only
// find a dongle by enumerating the bus itself.
//
// usb_adopt.c bridges the two without changing a line of librtlsdr:
// librtlsdr.c is compiled with its calls to libusb_init(),
// libusb_get_device_list(), libusb_open() and libusb_close() renamed to the
// owx_ functions there. Those wrap the descriptor with
// libusb_wrap_sys_device() and present it as the only device on the bus, so
// rtlsdr_open(&dev, 0) opens exactly the dongle the user gave permission for.

#ifdef __cplusplus
extern "C" {
#endif

// The descriptor the next rtlsdr_open() is to use. Consumed by that call.
void owx_usb_adopt_fd(int fd);

#ifdef __cplusplus
}
#endif
