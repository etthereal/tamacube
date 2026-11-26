# Tamacube web app

A plain web page for the board: connect it over USB, see whether there is newer firmware, and manage the files on its card.

* **Connect board** (in step 2 and on the multiplayer tab, one connection): opens the board's USB port (Web Serial, Chrome or Edge on a computer, on `https://` or `localhost`). It opens
  the port the way that leaves the running game alone. Close other programs that hold the port first.
* **Install Tamacube** (step 1): writes the release in `firmware/` to the board (bootloader, partition table, the Tamagotchi, Meets / On and Pix apps;
  never the Smart app, which contains code generated from a dump). It saves the running game first when the board can confirm that, and asks before
  going on when it cannot. The settings and saves in the chip are not erased. The line below it says whether there is a newer version.
* **Add your games** (step 2): the games on the card, or with "Show all files on the card" the whole card. It uses the serial commands `l`, `m`,
  `E`, `F`, `f` (docs/SERIAL.md), which need firmware of 25 November 2026 or later.
* **Simulate multiplayer** (second tab): links the board with a pretend Tamagotchi in the browser (`js/multiplayer.js`, from `web/js/app.js`).

## Running it

```
python -m http.server 8210 --directory webapp
```

then open http://localhost:8210 in Chrome or Edge.

## Where "latest version" comes from

`config.json` names the GitHub folder: `https://raw.githubusercontent.com/<repo>/<branch>/<path>/manifest.json`, here `maragotchi/tamacube`,
`main`, `webapp/firmware`. That works only while the repository is **public**: a page cannot read a private repository's files. Until then (or
offline) the page uses the copy next to it, `webapp/firmware/manifest.json`.

To publish a release: put the new `manifest.json` (and the firmware files it lists) in `webapp/firmware/` and push. The page compares the version in
it with the one the board reports (`TAMA_EMU32_VERSION` in `firmware/tama/src/app/version.h`), so **raise that number for every release**: the
firmware has said 1.2.0 through many builds, and the page cannot tell them apart.

`python tools/webapp_release.py` fills `webapp/firmware/` from the last build (the images and the manifest with their checksums).

## What is in it

* `index.html`, `style.css`: the page.
* `js/files.js`: the connection, the update line and the file browser.
* `js/board.js`, `js/serial-link.js`, `js/checksums.js`, `js/updates.js`: the board's serial protocol and the update source, copied from `web/js/` (the
  older web manager); `board.js` has the new `listAll`, `move` and `makeFolder`.

## Character pictures

The multiplayer's character pickers use `webapp/img/*-characters.png`. They are cut out of the game files (Bandai's art), so they are not in the
repository: make them from your own dumps with `node tools/make_art.mjs` (P's, iD L, Plus Color) and `python tools/make_tamago_art.py` (Tama-Go), then
copy `web/img/*.png` into `webapp/img/`. Without them the pickers show names only.
