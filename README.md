# TB 1200 TURBO

A 16-pad kit from your own samples, with the grit of an old 12-bit drum machine. It builds the kit, you lock what you like, and it saves a real MPC program.

![TB 1200 main page](docs/images/tb1200-main.png)

*Instrument plugin · MPC OS 3.10.1 or newer · Gen1 and Gen2 · v1.0.0*

Press **NEW KIT** and it fills the pads from a folder of drum hits. Turn on **ALL BREAKS** and the next kit comes from a folder of breaks, all in one choke group. Playback and exported kits are 12-bit at 22.4 kHz. **33** plays through a 4-pole ladder. **45** and **78** skip the filter, sample faster, then slow back, so the pitch stays and the highs fold in.

Free and open source (MIT), made by **AlohaMiscreant**. It is a fork of [PotentialKits](https://github.com/PotentialBreakfast/mpc-vst-potentialkits) by PotentialBreaks, itself a fork of [Lucky Dip](https://github.com/sd88me/mpc-vst-luckydip) by sd88me. Thanks to both. Not an E-mu product, and not affiliated with Akai or inMusic.

## Install

Needs MPC OS 3.10.1 or newer. In **Preferences → Enhancements (Beta)**, turn on **Enable Enhancements** and **External Plugin Support**.

1. Download the release zip.
2. Copy the folder `AlohaMiscreant - VST - TB 1200` into a folder named `VST2 Plugins` at the top of the MPC drive, a USB stick, or a card. Copy the folder itself, not just the files inside it.
3. Restart. Load **TB 1200** as a plugin instrument.

The operations guide is [MANUAL.txt](MANUAL.txt). It also ships inside the plugin folder.

## The two pages

![TB 1200 setup page](docs/images/tb1200-setup.png)

| Page | What's on it |
|---|---|
| **TB 1200** | Status, **NEW KIT**, **CLEAR PADS**, **PAD LOCK**, **PAD ROLL**, **EXPORT KIT**, the 16 pads, sample type, **GAIN**, **TUNE**, **START**, **END**, **PITCH**, and choke groups **OFF / 1 / 2 / 3 / 4** |
| **SETUP** | **DRUM LIBRARY**, **BREAKS**, **SAVE LOCATION**, status, **33 / 45 / 78**, and the same kit keys plus **ALL BREAKS**, **RUN STOP**, and **RESCAN SAMPLES** |

Hits are kept up to 2 MB and sorted by folder and file name. Breaks are anything in the breaks folder between 1 MB and 4 MB. A file or folder with "loop" in the name is skipped. An empty folder reads **NOT SET**.

**EXPORT KIT** writes an `.xpm` and a copy of the 16 samples. Drums are named by type (`KICK 1`, `SNARE 1`). A breaks kit is `BREAK 01`, `BREAK 02`, and so on.

## Building

[BUILD.md](BUILD.md). The release workflow is [`.github/workflows/release.yml`](.github/workflows/release.yml). It builds Gen1 (armv7) and Gen2 (aarch64) and checks the zips with the Open MPC tools.

## Open MPC

Listing it on [open-mpc.github.io](https://open-mpc.github.io/) needs a public GitHub repo and a release built by that workflow. The catalog entry to send them is [open-mpc.json](open-mpc.json). Fill in `repo` with `owner/name` before the pull request. `tested.json` is empty on purpose: the old PotentialKits hardware notes do not belong to this plugin, so it will not get a Verified badge until this build is tested and written down.

Do not push this tree to `PotentialBreakfast/mpc-vst-potentialkits`. That remote is the plugin this was forked from.

## License

MIT. See [LICENSE](LICENSE) and [THIRD_PARTY.md](THIRD_PARTY.md).
