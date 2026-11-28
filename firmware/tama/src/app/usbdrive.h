// "Load files via USB" (menu): the microSD card as a USB drive, so ROMs and downloads can be copied onto it from a PC (the owner, 23 and
// 27 November).
// The board's USB port is a USB Serial/JTAG device. A drive needs the port's other controller (USB OTG, TinyUSB), and which controller owns
// the chip's one USB PHY is kept in a register that a restart of the program does NOT reset: a first test left the port on the drive side
// after a restart, and the board was gone from the PC until its power was cut. So the way out always puts the port back (usbDriveStop)
// before it restarts; tested on 23 November (the board came back as a serial port by itself).
//
// The card is read and written sector by sector (SD.readRAW / writeRAW), the file system is not used while the PC has it, and the way out
// is a restart, so nothing the board had cached about the card's files is ever written over what the PC changed.
#pragma once
#include <Arduino.h>

// Is there a card the drive can serve (mounted, 512-byte sectors)?
bool usbDriveCardPresent();

// Starts the drive. The game must be saved and its card file closed first (lifecycleDriveBegin does both). False: no card.
bool usbDriveStart();

// USB power is there (the cable is plugged into something).
bool usbDriveCablePlugged();
// A PC has opened the drive (it has read from it).
bool usbDriveHostSeen();
// The PC ejected the drive: it is safe to unplug.
bool usbDriveEjected();

// Puts the USB port back to serial / JTAG, for the restart that follows.
void usbDriveStop();

// After a restart out of the drive: prints how much internal RAM the drive took (it cannot while the PC has the port).
void usbDriveBootReport();
