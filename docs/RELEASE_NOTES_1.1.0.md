# VR-WakerHD 1.1.0: Standalone Fixes

VR mode by VR-WakerHD (https://github.com/VR-WakerHD/)

**The Legend of Zelda: The Wind Waker HD, in VR.** VR-WakerHD is an unofficial VR version of *The Wind Waker HD*
built on the [ZeldaWWHDRecomp](https://github.com/ZeldaWWHDRecomp/ZeldaWWHDRecomp) native port. You play in first
person at Link's eyes, with head tracking, motion controls and a physical sword, on PC VR (OpenXR) and standalone on
Meta Quest 3 / 3S.

> **No game is included.** You need your own, legally obtained copy of the Wii U game. Setup builds the game on your
> device from your own files; these downloads contain no game code, game data or keys.

1.1 is a **fix release for standalone headsets**: a crash when changing areas, a sharper picture and less GPU work on
the Quest 3 / 3S, a steadier world with frame synthesis, and the first fixes from Steam Frame players' reports.

## Downloads

| Platform | File |
|---|---|
| Windows PC (x86-64) | `VR-WakerHD-Windows-1.1.0-x86_64.zip` |
| Linux PC (x86-64, glibc 2.35+) | `VR-WakerHD-Linux-1.1.0-x86_64.AppImage` |
| Meta Quest 3 / 3S (standalone) | `VR-WakerHD-Quest3-1.1.0.apk` |
| Steam Frame (SteamOS, arm64) | `VR-WakerHD-SteamOS-aarch64-1.1.0.AppImage` |
| What to install on Linux, per distribution | `required_packages.txt` |

New here? [How to install](https://github.com/VR-WakerHD/VR-WakerHD/blob/main/docs/INSTALLATION.md) ·
[Compatibility](https://github.com/VR-WakerHD/VR-WakerHD/blob/main/docs/COMPATIBILITY.md) ·
[Quest guide](https://github.com/VR-WakerHD/VR-WakerHD/blob/main/docs/QUEST.md) ·
[Tutorial video](https://youtu.be/a98maOC3x24)

## All platforms

- **Fixed a crash when moving to a new area.** For a moment while the game swapped areas, VR could still read Link
  after the game had removed him. Seen on a Quest 3, but it could happen anywhere.

## Quest 3 / 3S

**A sharper picture**
- Textures are sharper. The game draws a smaller picture and the headset enlarges it, so textures were picked for the
  small size and looked soft once enlarged. They are now picked for the size you see. This is automatic, with no setting
  to change.

**Frame synthesis (Auto, at half the refresh rate)**
- **The world no longer shakes when you look around.** The sky, the sea and much of the scenery had no motion
  information, so each made-up frame moved them with your head and the next real frame put them back.
- **Much less GPU work:** the motion pass now draws only things that actually move. In the heaviest places it took up to
  13.7 ms of a 31.6 ms frame.
- No motion work at all while frame synthesis is paused (30 fps at 90 or 120 Hz).

**Less GPU work with effects switched off**
- With the shadow map and bloom off, their full-screen passes no longer do their work anyway (about 5 ms and 3.7 ms a
  frame in a Quest 3 log).
- With the shadow map and ambient occlusion off, the lighting is worked out at half size, and the switched-off bloom at a
  quarter. The picture looks the same.
- Characters and objects too small to see (under about 2 pixels) are no longer drawn, within the draw distance.
- The GamePad's picture is really skipped while it is put away. 1.0 tried this, but it never took effect.

## Steam Frame (SteamOS)

- **Fewer hitches at a steady frame rate:** a timing correction from older builds kept undoing itself, causing a hitch
  each time (12 in about 3 minutes in the player's log). The same fix already helped the Quest 3.
- **The launcher no longer uses CPU while you play.** It kept drawing its window behind the game, using 40-68 % of a CPU
  core the game needed.
- **A likely fix for Link's hands looking doubled and smeared.** If you still see it, please send your log.
- Characters and objects too small to see are no longer drawn

## PC VR

- The launcher no longer uses CPU while a game it started is running.

## Known issues

- Body VRIK: if Link faces away from you in a jump, roll or knockback, his arms can cross behind his back.
- True Height: if your arms-out measurement isn't picked up, use Manual height.
- With a tall height, the view can reach through low doorways and ceilings, so duck if you're tall.
- Quest: the first setup is long. Keep the headset charging.
- Steam Frame builds have not been confirmed on the device by us yet.
- Entering a new area can still cause a short hitch the first time.
- Streaming headsets: try 90 Hz with Capped 45 first, and use a cable if you can.

## 4K Texture Pack

Included is a quick and easy program to make WW 4K HD textures! Simply start texture_studio.exe, go to the "Quickstart" tab and read the directions. Once the textures are done, to activate them, start up the game, click-in the left analog stick to open the VR options, go to Mods, Community, and check off all 6 packs. Then close and restart the game and the textures will take effect.

https://github.com/VR-WakerHD/ZeldaWWHD-TextureStudio/releases/tag/v1.1.0

## License and credit

The VR mode is **GPL-3.0-or-later with a credit term**: if you share it, changed or not, keep the credit **"VR mode by
VR-WakerHD (https://github.com/VR-WakerHD/)"** in the source and where users see it. The original port's code stays
**MPL-2.0**. Built on [ZeldaWWHDRecomp](https://github.com/ZeldaWWHDRecomp/ZeldaWWHDRecomp). The game itself belongs to
Nintendo; this is an unofficial fan project.
