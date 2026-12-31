# Changelog

## 1.0.3

- The main-page status line is a short count, so it stays inside the window instead of running over the rules.
- SAMPLE TYPE sits to the right of its label. The value no longer draws on top of the words.
- The faders no longer paint a second set of rules over the engraved ones.

## 1.0.2

- Saving a kit no longer writes a MANIFEST.txt next to the program.
- On SETUP, the second box on DRUM LIBRARY and on BREAKS is another library, chosen the same way as the first. It is not a folder inside the first one.

## 1.0.1

- The installer is rebuilt with the current Open MPC kit. On a Live III it finds `VST2 Plugins` instead of assuming `/sdcard/Synths`. It also refuses firmware older than 3.10.1 before it changes anything.
- The MIT licence and the third-party notice travel inside the zip.
- The sound, the pads, and saved kits are the same as 1.0.0.

## TB 1200 1.0.0

TB 1200 TURBO is its own plugin, built on this fork. It is not a new version of PotentialKits. The notes below are that earlier plugin.

- Two pages: TB 1200 and SETUP.
- 12-bit, 22.4 kHz. 33 uses a 4-pole ladder. 45 and 78 skip it and fold the highs in.
- A drum folder (hits up to 2 MB) and a separate breaks folder (1 MB to 4 MB).
- ALL BREAKS and RUN STOP.
- Export names files by type: KICK 1, or BREAK 01 for a breaks kit.

## 1.4.0 (2026-12)
- Bigger buttons, easier to tap: every button, preset and switch on the screen is now at least 48 pixels each way (the size Akai recommends), and a switch now flips wherever you touch its box, its name included.
- Control names under knobs and switches are bigger (22 px) and easier to read from arm's length.
- Built and checked with Akai's MPC Plugin SDK 1.2.
- The sound, the Q-Links, your USER slots and saved projects are unchanged.
- Its own tile in the MPC's Sounds mode and its own icon on the TRACK EDIT button, instead of the plain grey ones.

## 1.3.0 (2026-11)
- New **Hi-Fi** look (the fifth on the LOOK selector, from PotentialBox): walnut cheeks, a brushed charcoal faceplate, raised panels, domed knobs lit in the plugin's colour, moulded cream keys and green glass displays.
- The LOOK selector now has five looks: Print Plate, Night Rack, Colour Block, Vintage and Hi-Fi.

## 1.2.0 (2026-11-15)

- A fourth look, **Vintage** (Potential1200's late-80s drum-machine look), on the LOOK keys.

## 1.1.1 (2026-11-14)
- **MP3 sounds.** MP3 files in your sound folders are found and played like WAV and AIFF. When you export a kit, an MP3 pad is saved as a WAV beside the program, because the MPC loads WAVs there.

## 1.1.0 (2026-11-14)
- **Fixed: SAVE, then a USER KITS slot, saved nothing.** One touch on a button reaches the plugin as two quick flips (on, then straight back off); SAVE switched itself off before the slot tap. The second flip is now ignored and SAVE stays lit until you tap a slot.
- **Fixed: LOCK unlocked straight away** (the * showed for a moment), for the same reason.
- **Simpler pages:** KIT, STYLES, SAVE, SETUP. The POOL page is gone: **TYPE** on the KIT page picks what a pad plays (AUTO, KICK, SNARE ... BASS, SYNTH ... VOX, OTHER) and gives the pad a new sound of that type in one tap. **ROLL** is on the KIT page too.
- USER KITS and EXPORT KIT share the new SAVE page, with the status line, so you can see "Saved to USER 3".
- PLAY, CLEAR, FAVOURITE and REJECT are off the screen (tap a tile to hear it). Saved projects, USER kits and automation are unchanged.

## 1.0.0 (2026-11)
First release of PotentialKits, a fork of sd88me's Lucky Dip 1.0.0.
- **KIT STYLES:** CLASSIC, BOOM BAP, LO-FI, TRAP, HOUSE, DUSTY JAZZ, PERCUSSION, ELECTRO and WEIRD, one tap each.
- **ROLL** with MILD, MEDIUM and WILD.
- **PITCH, DECAY and CHOKE** on every pad, in playback and in the exported kit (changed pads written as heard, choke as mute groups).
- **USER KITS:** 8 slots, kept beside the VST2 Plugins folder.
- **The KIT page:** 16 tiles laid out like the MPC's pads, with the selected pad beside them.
- The PotentialSuite looks (Print Plate, Night Rack, Colour Block) and a MANUAL page.
- Files live in the plugin's `data/` folder (kept by updates); kits go to `PotentialKits/Kits` on the plugin's drive by default.
- Lucky Dip's engine, library scan, classifier, level matching and export are unchanged otherwise.
