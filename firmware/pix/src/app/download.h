// CONNECT > DOWNLOAD without a camera. The toy's download screen reads a QR code with its camera and gives the pet the item the code
// names (the items are all in the toy already; a code is only a group and a number: tools/pix/README.md "Download codes"). The board has
// no camera, and the toy's code reader keeps its CPU fully busy: the board ran that screen at 1.6 frames a second, and a code drawn
// into the camera's frame took the toy longer to read than anyone would wait (tried 13 November). So the core's host hook is on
// (pix_qr_host: the reader's work is skipped, and its answer comes from the host), and when the toy opens a screen that reads codes
// the board shows a list of the catalogue's items (download_items.h). The one chosen is handed to the hook as the payload its code
// holds (qrcode3.h, pix_qr_give); the toy takes it as read at its reader's next look, and everything after that is the toy's own: its
// checks, the item on its rays, the room, its save. Leaving the list with C presses the toy's C, which leaves the screen.
// "A screen that reads codes" is known by the reader task's context pointer in the toy's RAM (not 0 while the task exists: Pix Party
// 0x30000740, v3 0x3000063C). PLAYDATE > INVITE and GIFTS > RECEIVE use the same reader, so the list opens there too.

#pragma once
#include <Arduino.h>

// From the loop task, between the toy's frames. True when the list was shown: the toy stood still meanwhile (the caller starts its
// clock again, as after the menu).
bool downloadPoll();
bool downloadReaderOn();  // the toy is in a screen that reads codes (the colour dots stay away)
bool downloadPressC();    // the list was left with C: the toy's C is down now
