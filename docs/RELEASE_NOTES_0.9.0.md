# VR-WakerHD 0.9.0: New Launcher and Smoother Gameplay

VR mode by VR-WakerHD (https://github.com/VR-WakerHD/)

**The Legend of Zelda: The Wind Waker HD, in VR.** VR-WakerHD is an unofficial VR version of *The Wind Waker HD*
built on the [ZeldaWWHDRecomp](https://github.com/ZeldaWWHDRecomp/ZeldaWWHDRecomp) native port. You play in first
person at Link's eyes, with head tracking, motion controls and a physical sword, on PC VR (OpenXR) and standalone on
Meta Quest 3 / 3S.

> **No game is included.** You need your own, legally obtained copy of the Wii U game. Setup builds the game on your
> device from your own files; these downloads contain no game code, game data or keys.

0.9.0 brings a **brand-new launcher** and a **full merge with ZeldaWWHDRecomp 0.6.2**. Together with our own work on
heavy scenes, stalls and CPU use, it should play noticeably smoother. It also fixes the final battle, the tablet
GamePad and the mini-games in first person.

## Downloads

| Platform | File |
|---|---|
| Windows PC (x86-64) | `VR-WakerHD-Windows-0.9.0-x86_64.zip` |
| Linux PC (x86-64, glibc 2.35+) | `VR-WakerHD-Linux-0.9.0-x86_64.AppImage` |
| Meta Quest 3 / 3S (standalone) | `VR-WakerHD-Quest3-0.9.0.apk` |
| Steam Frame (SteamOS, arm64) | `VR-WakerHD-SteamOS-aarch64-0.9.0.AppImage` |
| What to install on Linux, per distribution | `required_packages.txt` |

New here? [How to install](https://github.com/VR-WakerHD/VR-WakerHD/blob/main/docs/INSTALLATION.md) ·
[Compatibility](https://github.com/VR-WakerHD/VR-WakerHD/blob/main/docs/COMPATIBILITY.md) ·
[Quest guide](https://github.com/VR-WakerHD/VR-WakerHD/blob/main/docs/QUEST.md) ·
[Tutorial video](https://youtu.be/a98maOC3x24)

## Highlights

### A brand-new launcher

- **A title-screen main menu:** Play in VR, Play flat, Settings and Extract game, in the style of the game's logo.
- **One settings window** with six sections: General, Camera and comfort, Menus and HUD, Controllers, Graphics and
  Extract game. X, Esc or B takes you back, and it asks before dropping unsaved changes.
- **Show Launcher in Headset (PC VR):** tick the box at the bottom right, and the launcher appears on a panel in front
  of you. Point and pull the trigger to click, and use the thumbstick to scroll.
- **Easier game setup:** type or paste a path, or drag your files onto the window (PC).

### Merged with ZeldaWWHDRecomp 0.6.2

More than 2,300 commits from the original port since the version 0.8.0 was based on:

- **Clearer sound:** the high notes the port used to lose are back.
- **Sharper text** at higher resolutions.
- **The Japanese release of the game is supported.**
- **Faster updates:** updating recompiles only the game code that changed. Moving to 0.9.0 itself still rebuilds it.
- **Less rendering work:** fewer render passes, and cheaper clouds and cloud shadows.
- **Game fixes:** a crash in a late Rito Aerie cutscene, a halt at Beedle's Shop Ship, and music missing after loading a
  save state from the title screen.
- **More for mods:** item modes, larger packages, live room editing, and music streamed from a mod's own package.

## Gameplay fixes

**Final battle**
- Zelda's light arrows bounce off your raised shield wherever you hold your hand, and fly at Ganondorf.

**Tablet GamePad**
- The save menu shows on the tablet.
- Tap a treasure chart to see the whole chart, with an X to close it.
- Each press of a page arrow turns one page.

**Mini-games in first person**
- Timers, hit counters and scores now show, and only during the mini-games: mail sorting, the boat race, Orca, Sploosh
  Kaboom and the cannon game.
- The auction's A meter and bid box are in the middle of your view, so you can bid again.

**Bow, hookshot and sword**
- Fire, ice and light arrows shoot as fast as normal ones.
- The hookshot no longer pulls you through walls.
- Diagonal upward swings count as upward swings, and upward swings can be toggled on and off

**Movement**
- You ride moving platforms instead of sliding off them.
- Climbing left and right on vines works in first person.

**Pushing**
- Poes, Wizzrobes, Phantom Ganon, Medli and Makar are never pushed.
- Enemies no longer tip over, flying enemies keep their balance, and frozen ones stay on the floor.

**Wind Waker**
- The Wind God's Aria reads its third note (down) correctly.

**Picture and menus**
- Disable heat haze also removes the blur seen in Fire/Hot Areas.
- The VR menu is shorter: 60 rarely used settings are hidden. The values you set still apply.

## Platform fixes

### Quest 3 / 3S

- Less Screen Jitter when moving, however still needs more user feedback.
- The game no longer wastes CPU while it waits for its own helper threads.
- Auto frame rate is no longer paused by a check meant for SteamVR.
- When many new things appear at once, the picture no longer stops to wait for their shaders.
- The app's own code is now compiled with ThinLTO and PGO, as the game itself already was.

### Steam Frame (SteamOS)

- The game and the app are compiled with ThinLTO and PGO and tuned for the Frame's CPU.
- It gets the Quest's CPU improvements, with its frames lined up with the headset's.
- Choosing your game file during setup works in Gaming Mode.
- A likely fix for parts of ships missing in one eye. If you still see it, please send your log.

### PCVR

- **Heavy scenes run much better:** in our tests the Molgera refight went from 38-56 to 89-90 fps, and Dragon Roost Cavern
  from about 85 to 89-90.
- Fewer stalls: the game's main thread keeps a CPU core to itself, and the game's memory is prepared at start.
- Saving from the VR menu no longer freezes the picture for a third of a second.
- The shaders of the places you played last are ready at start.
- The file picker works on more desktops in Linux.

## Known issues

- Quest: the first setup is long. Keep the headset charging.
- The Quest jitter fix was made from players' logs. If you still see jitter, please send yours.
- Steam Frame builds have not been confirmed on the device by us yet.
- Entering a new area can still cause a short hitch the first time.
- Streaming headsets: try 90 Hz with Capped 45 first, and use a cable if you can.
- True size: in low doorways and ceilings the view can reach through the ceiling, so duck if you're tall.

## 4K Texture Pack

Included is a quick and easy program to make WW 4K HD textures! Simply start texture_studio.exe, go to the "Quickstart" tab and read the directions. Once the textures are done, to activate them, start up the game, click-in the left analog stick to open the VR options, go to Mods, Community, and check off all 6 packs. Then close and restart the game and the textures will take effect.

https://github.com/VR-WakerHD/ZeldaWWHD-TextureStudio/releases/tag/v0.1.0

## License and credit

The VR mode is **GPL-3.0-or-later with a credit term**: if you share it, changed or not, keep the credit **"VR mode by
VR-WakerHD (https://github.com/VR-WakerHD/)"** in the source and where users see it. The original port's code stays
**MPL-2.0**. Built on [ZeldaWWHDRecomp](https://github.com/ZeldaWWHDRecomp/ZeldaWWHDRecomp). The game itself belongs to
Nintendo; this is an unofficial fan project.
