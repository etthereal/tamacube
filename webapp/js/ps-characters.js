// The characters of the English P's game itself (all 44 it draws), in the game's own order. The position is the character number the game keeps for a Tamagotchi (RAM 0x13f2, see
// Partner.applySpecies); it is sent to the other handheld in a link, which draws that character when this one visits. The game's name table (ROM 0x5570d0) is in a
// different order for the adults, so the names were matched to the pictures the game draws for each number (set the number, look at the room, compare with the wiki's
// pictures): the first ten and Mametchi follow the table; the rest were identified by shape. Numbers 14 and 15 are two characters the game's name table has no name for (a green sprout with a ball, a red house), so they are described; the rest, 11 to 43, were identified against the wiki's pictures.
export const PS_ROM_NAMES = [
  "Aokumotchi", "Pinkbotchi", "Mitsumarutchi", "Turtletchi", "Terupotchi", "Petithanatchi", "Maimaitchi", "Cosmotchi", "Neotchi", "Nokobotchi",
  "Mametchi", "Kuchipatchi", "Spacytchi", "Memetchi", "Green sprout", "Red house", "Himespetchi", "Righttchi", "Knighttchi", "Tacttchi",
  "Nandetchi", "Doyatchi", "Gotchimotchi", "Shirimotchi", "Charatchi", "Monakatchi", "Mogumogutchi", "Karakutchi", "Acchitchi", "Yumemitchi",
  "Kiraritchi", "Waltztchi", "Amiamitchi", "Chokomakatchi", "Yukinkotchi", "Hoshigirltchi", "Butterflytchi", "Harptchi", "Patitchi", "Kiramotchi",
  "Furifuritchi", "Amakutchi", "Julietchi", "Pekopekotchi",
];
