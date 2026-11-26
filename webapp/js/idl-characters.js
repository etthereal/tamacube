// The characters of Tamagotchi iD L, from the Tamagotchi Wiki's "Tamagotchi iD L/Character list" (https://tamagotchi.fandom.com): the baby, child,
// teen and adult characters of the three versions of the game (Original, 15th Anniversary, Princess Spacy; a character in several versions is listed
// once) and the Tama Pets. [name, gender]. The names are the wiki's page names; the pictures are the game's own (tools/make_art.mjs).
export const IDL_CHARACTERS = {
  Baby: [["Yurapatchi", "M"], ["Nittobotchi", "M"], ["Choribotchi", "F"], ["Momoirotchi", "F"], ["Hyurutchi", "M"], ["Omututchi", "M"], ["Marutchi", "F"], ["Memeputchi", "F"]],
  Child: [
    ["Nannokitchi", "M"], ["Kaubotchi", "M"], ["Furutsupantchi", "M"], ["Kingyobotchi", "F"], ["Paletchi", "F"], ["Rolltchi", "F"],
    ["Daiyatchi", "M"], ["Ahirukutchi", "M"], ["Tamatchi", "M"], ["UFOtchi", "F"], ["Kusatchi", "F"], ["Tororotchi", "F"],
  ],
  Teen: [
    ["Hanikamitchi", "M"], ["Bokuhoshitchi", "M"], ["Happabouyatchi", "M"], ["Painaputchi", "F"], ["Sabosabotchi", "F"], ["Hineonetchi", "F"],
    ["Kujakutchi", "M"], ["Sunnytchi", "M"], ["Young Oyajitchi", "M"], ["Morutchi", "F"], ["Mikazukitchi", "F"], ["Puddingtchi", "F"],
  ],
  Adult: [
    ["Mametchi", "M"], ["Kuromametchi", "M"], ["Shinshitchi", "M"], ["Paintotchi", "M"], ["Kuishinbotchi", "M"], ["Kuchipatchi", "M"], ["Shoottchi", "M"],
    ["Gozarutchi", "M"], ["Sunopotchi", "M"], ["Kikitchi", "M"], ["Bokutchi", "M"], ["Guriguritchi", "M"], ["Spacytchi", "M"], ["Herotchi", "M"],
    ["Mystartchi", "M"], ["Otogitchi", "M"], ["Nonopotchi", "M"], ["Oyajitchi", "M"], ["Rednosetchi", "M"], ["Prince Tamahiko", "M"],
    ["Pipospetchi", "M"], ["Akaspetchi", "M"],
    ["Lovelitchi", "F"], ["Melodytchi", "F"], ["Moriritchi", "F"], ["Chamametchi", "F"], ["Memetchi", "F"], ["Perotchi", "F"], ["Shigurehimetchi", "F"],
    ["Makiko", "F"], ["Pichipitchi", "F"], ["Flowertchi", "F"], ["Pompomtchi", "F"], ["Agetchi", "F"], ["Watawatatchi", "F"], ["Nachuratchi", "F"],
    ["Uwasatchi", "F"], ["Madonnatchi", "F"], ["Giragiratchi", "F"], ["Himetchi", "F"], ["Antoinetchi", "F"], ["Heroinetchi", "F"], ["Mimitchi", "F"],
    ["Momotchi", "F"], ["Dazzilitchi", "F"], ["Princess Tamako", "F"], ["Himespetchi", "F"],
  ],
  "Tama Pets": [
    ["Bagubagutchi", ""], ["Doremitchi", ""], ["Puchiberitchi", ""], ["Hapihapitchi", ""], ["Sopratchi", ""], ["Chitchi", ""], ["Harapparatchi", ""],
    ["Onsenmoguratchi", ""], ["Shurikentchi", ""], ["Rubytchi", ""], ["Kizunatchi", ""],
  ],
};
export const IDL_NAMES = Object.values(IDL_CHARACTERS).flat().map(([name]) => name);

// The game's own character numbers (the first byte of its save): 0..47 follow the wiki's Original Version list (babies, children, teens, adults: males
// then females), checked against the game's sprites. 48..62 are fifteen more adults (from the other two versions) whose names are not matched yet.
export const IDL_BY_ID = [
  "Yurapatchi", "Nittobotchi", "Choribotchi", "Momoirotchi",
  "Nannokitchi", "Kaubotchi", "Furutsupantchi", "Kingyobotchi", "Paletchi", "Rolltchi",
  "Hanikamitchi", "Bokuhoshitchi", "Happabouyatchi", "Painaputchi", "Sabosabotchi", "Hineonetchi",
  "Mametchi", "Kuromametchi", "Shinshitchi", "Paintotchi", "Kuishinbotchi", "Kuchipatchi", "Shoottchi", "Gozarutchi", "Sunopotchi", "Kikitchi", "Bokutchi",
  "Guriguritchi", "Spacytchi", "Herotchi", "Mystartchi",
  "Lovelitchi", "Melodytchi", "Moriritchi", "Chamametchi", "Memetchi", "Perotchi", "Shigurehimetchi", "Makiko", "Pichipitchi", "Flowertchi", "Pompomtchi",
  "Agetchi", "Watawatatchi", "Nachuratchi", "Uwasatchi", "Madonnatchi", "Giragiratchi",
  ...Array.from({ length: 15 }, (_, i) => `Another adult ${i + 1}`),
];
export const IDL_GROUPS = [["Baby", 0, 4], ["Child", 4, 10], ["Teen", 10, 16], ["Adult", 16, 48], ["More adults", 48, 63]];   // [name, first id, end id)
