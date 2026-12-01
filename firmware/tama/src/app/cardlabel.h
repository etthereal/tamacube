#pragma once

// The card's name, as a PC shows it when the board is a USB drive: "tamacube" (the owner, 30 November). A card that comes from a Raspberry
// Pi is called "bootfs", one fresh from a camera often has none. The name is in two places on a FAT card, the boot sector (and its FAT32
// backup copy) and a "volume label" entry in the top folder; Windows reads the second. Only those 11 bytes are changed, only when the
// name is "bootfs" or empty, and only right after the first mount (nothing holds the old sectors then; romcard.cpp remounts after it).

// Reads the card's boot sector and top folder and prints what it finds (serial i). With `rename`, also writes the new name when the old
// one is "bootfs" or empty. True when it wrote something (the caller remounts).
bool cardLabelCheck(bool rename);
