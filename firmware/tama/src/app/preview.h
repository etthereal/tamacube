// The running game's picture for the game list (TamaBoard's board_games: "<rom>.prv" beside the ROM on the card).
#pragma once
#include <Arduino.h>

// The picture as the handheld drew it, RGB565 (128x128 for every game here; the Plus Color's with the petting hearts). `image` holds
// GRAM_W x GRAM_H pixels. False: no memory for it.
bool gameCopyPicture(uint16_t *image, int *w, int *h);

// Stores the running game's picture, unless its screen is blank (asleep, or still starting). Mounts the card if nothing holds it.
void previewSave();
// Called every loop: a picture 20 s after the game started, then every five minutes.
void previewTick();
