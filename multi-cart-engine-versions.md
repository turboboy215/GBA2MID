# Engine versions in the multi-game carts

These versions were read from the version strings in each ROM (GAX, Krawall, GBAModPlay). For the Crash/Spyro Fusion games, I also checked which code refers to each string. Carts that are all MP2K, or that use engines without a version string, are not listed.

## How to read the Crash/Spyro Fusion carts

Spyro Fusion / Spyro Orange and Crash Bandicoot Fusion / Crash Purple each contain three GAX version strings:

- **3.03A-NJ (Mar 5 2003), twice.** Both copies are referenced only by code inside the two multiboot images embedded in the game (the link-play clients sent to the other GBA). The images start at 0xF57AD4 and 0xF7AAEC in Spyro Fusion (E), and at 0xF20CDC and 0xF43CC8 in Crash Fusion (E).
- **3.05 (Aug 13 2003) in Spyro and 3.03A (Jun 30 2003) in Crash.** These strings are referenced from the cartridge code itself, so they are the build the main game plays with.

The standalone rows on the sheet currently say 3.03A-NJ for Spyro Fusion, Spyro Orange, Crash Fusion and Crash Purple. By this evidence the main game is 3.05 for both Spyro games and 3.03A for both Crash games, with 3.03A-NJ used only in the link-play multiboot images.

## Versions per cart

| Cart | Game | Version |
|---|---|---|
| Crash & Spyro Super Pack Volume 3 (E), Crash Purple & Spyro Orange (U) | Spyro Fusion / Spyro Orange | GAX 3.05 (Aug 13 2003); link multiboot images: GAX 3.03A-NJ (Mar 5 2003) |
| same | Crash Bandicoot Fusion / Crash Purple | GAX 3.03A (Jun 30 2003); link multiboot images: GAX 3.03A-NJ (Mar 5 2003) |
| Crash & Spyro Super Pack - Season of Ice & The Huge Adventure (U) | Crash Bandicoot - The Huge Adventure | GAX 2.01D (Sep 28 2001) |
| Crash & Spyro Super Pack Volume 2 (E) | Crash Nitro Kart | GAX 3.05 (Aug 13 2003) |
| Crash Superpack - N-Tranced & Crash Nitro Kart (U) | Crash Bandicoot 2 - N-Tranced | GAX 3.01 (Sep 13 2002) |
| same | Crash Nitro Kart | GAX 3.05 (Aug 13 2003) |
| Spyro - Season of Ice & Crash Bandicoot 2 - N-Tranced (E) | Crash Bandicoot 2 - N-Tranced | GAX 3.01 (Sep 13 2002) |
| Golden Nugget Casino & Texas Hold'em Poker (E)/(U) | Golden Nugget Casino | GAX v2.01a (Jun 6 2001) |
| Madagascar & Shrek 2 (E)/(U), Madagascar - Operation Penguin & Shrek 2 (E)/(U) | Madagascar / Operation Penguin | GAX 3.05A (Aug 16 2004) |
| same | Shrek 2 | GAX 3.03A (Jun 30 2003) |
| Shrek 2 & Shark Tale (E)/(U) | Shark Tale | GAX 3.05 (Aug 13 2003) |
| same | Shrek 2 | GAX 3.03A (Jun 30 2003) |
| Scooby-Doo! - Mystery Mayhem & Cyber Chase (E)/(U) | Scooby-Doo! - Mystery Mayhem | GAX 3.03A (Mar 5 2003) |
| Spider-Man - Mysterio's Menace & X2 - Wolverine's Revenge (U) | Spider-Man - Mysterio's Menace | GAX v2.01b (Jun 22 2001) |
| same | X2 - Wolverine's Revenge | GAX 3.01 (Sep 13 2002) |
| SpongeBob BfBB & Jimmy Neutron (E), BfBB & Nicktoons FFF (U), BfBB & Fairly OddParents BdR (U), SuperSponge & BfBB (E) and (E) (M2) | SpongeBob - Battle for Bikini Bottom | GAX 3.03A (Mar 5 2003) |
| SpongeBob SuperSponge & Revenge of the Flying Dutchman (E)/(U) | Revenge of the Flying Dutchman | GAX 2.11 (Dec 28 2001) |
| Tony Hawk's Underground & Kelly Slater's Pro Surfer (U) | Tony Hawk's Underground | GAX 3.03A (Jul 21 2003) |
| Power Rangers - Ninja Storm & Time Force (E)/(F)/(G)/(U) | Time Force / La Force du Temps | GAX v2.01b (Jun 8 2001) |
| Harry Potter Collection (E) | Harry Potter and the Prisoner of Azkaban | Krawall, $Date: 2003/09/01 |
| Pferd and Pony - Mein Pferdehof & Lass Uns Reiten 2 (G) | Lass Uns Reiten 2 | Krawall, version.h 2005-04-21 |
| Asterix & Obelix Bash! + XXL, LEGO Bionicle & Knights' Kingdom, V-Rally 3 & Stuntman | the GBAModPlay game | GBAModPlay v3, as you said (the string is the same "GBAModPlay (C) Logik State" in each) |
