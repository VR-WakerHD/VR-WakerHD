# VR-WakerHD 0.8.0: Physical Pushing Mechanics with Hands and Blade

VR mode by VR-WakerHD (https://github.com/VR-WakerHD/)

**The Legend of Zelda: The Wind Waker HD, in VR.** VR-WakerHD is an unofficial VR version of *The Wind Waker HD*
built on the [ZeldaWWHDRecomp](https://github.com/ZeldaWWHDRecomp/ZeldaWWHDRecomp) native port. You play in first
person at Link's eyes, with head tracking, motion controls and a physical sword, on PC VR (OpenXR) and standalone on
Meta Quest 3 / 3S.

> **No game is included.** You need your own, legally obtained copy of the Wii U game. Setup builds the game on your
> device from your own files; these downloads contain no game code, game data or keys.

0.8.0 makes your **blade and hands solid**: press, drag or swing them into enemies and objects and they get pushed,
and shielded enemies **deflect your blade**. The rest of this release is fixes, smoother frames on Quest and Windows,
and more reliable motion controls.

## Downloads

| Platform | File |
|---|---|
| Windows PC (x86-64) | `VR-WakerHD-Windows-0.8.0-x86_64.zip` |
| Linux PC (x86-64, glibc 2.35+) | `VR-WakerHD-Linux-0.8.0-x86_64.AppImage` |
| Meta Quest 3 / 3S (standalone) | `VR-WakerHD-Quest3-0.8.0.apk` |
| Steam Frame (SteamOS, arm64) | `VR-WakerHD-SteamOS-aarch64-0.8.0.AppImage` |
| What to install on Linux, per distribution | `required_packages.txt` |

New here? [How to install](https://github.com/VR-WakerHD/VR-WakerHD/blob/main/docs/INSTALLATION.md) ·
[Compatibility](https://github.com/VR-WakerHD/VR-WakerHD/blob/main/docs/COMPATIBILITY.md) ·
[Quest guide](https://github.com/VR-WakerHD/VR-WakerHD/blob/main/docs/QUEST.md) ·
[Tutorial video](https://youtu.be/a98maOC3x24)

## New features and how to use them

### Physical pushing with your hands and blade

Your sword is no longer a ghost that passes through things. The blade and Link's hands are solid objects.

1. **Push with the blade:** hold, press, drag or swing the blade into an enemy, block, pot or bomb flower. It moves the way
   the blade moves: left to right pushes it right, a thrust pushes it away, and it slides along the floor.
2. **Push with your hands:** with nothing in that hand, press or swing it into an enemy or a pot. Press it into a push
   block's face to push the block, as in the game.
3. **Weight matters:** light enemies follow the blade, heavier ones resist and the blade sinks in, and the heaviest
   hold against a soft press. Things that can't move in the game stay put.
4. **Only what should move:** friendly characters and extras are left alone. Only enemies and things you can carry or
   throw are pushed.


Settings in the VR menu: "Blade pushes", "Hands push", "Push strength" (100 by default), "Push softness",
"Push slide (ground friction)", "Swing impact", "Upward swing lift" and "Pressed blade cuts from". 
### Blade deflections from enemies

Enemies with shields now defend themselves against your real blade. Swing into a shielded enemy's front and the blade
is deflected, as it is by the game's own shields. Get round to its side or back to land the hit.

## Fixes

**Sword and items**
- A swing counts from 6.0 m/s (adjustable with "Swing counts from"), so small wrist flicks no longer hit.
- Upward swings cut only when fast with the blade's edge leading ("Upward swings", "Upward swing cuts from",
  "Edge leads within").
- The drawn sword always follows your tracked hand and no longer wobbles.
- Pots and bomb flowers are picked up by closing your grip on them, and bomb flowers can be thrown by hand.
- The empty bottle is held out and swung by your hand.
- The Mirror Shield's light comes from the shield in your hand.
- Fire, ice and light arrows show their effect on the arrow's head, on land and on the boat.
- The Deku Leaf no longer fans by itself when you take it out in first person; your swing fans it.
- Skull Hammer: swings by hand hit the Helmaroc King more easily, from any side of his head.
- Ropes and the grappling hook: the left grip turns Link to your view, and the hook aims up to 85 degrees.
- The Power Bracelets sit in the right place on the hands.
- The item wheel opens with the sword hand's trigger even with the sword out.
- The tablet GamePad comes out before R, and R is ignored while it is out.

**Wind Waker and command mode**
- Conducting follows the game beat, and in first person Link faces your way.
- Conducting keeps the King of Red Lions' view and the boat's Free Roam Camera.
- The song list opens only from the menu button, and shows on the tablet when you look down.
- The note grid in song lessons no longer flickers.
- Command mode (Medli, Makar, stone heads): the right stick turns the camera round them, and Return is on the trigger
  and right stick down.

**First person and views**
- First person stays on through a ReDead's shriek and grab, and while a Poe enters Link.
- The stick follows the way Link faces on walls, ladders, ledges and boxes.
- Conversation text follows your head in first person ("First person conversations: the text follows your head", on by default).
- The desktop window's VR View shows the game's UI, the GamePad panel and the item wheel too.

**Performance and smoothness**
- Quest 3: the game's frames are lined up with the headset's (30 fps on 90 Hz, one step a frame) for steadier motion.
- Weather, particles and many meshes are drawn in far fewer calls (the Earth Temple's weather especially), and the
  renderer's lookups are faster.
- Fewer frame drops at busy spots at sea, at full quality.
- With the shadow map off, the game no longer does its hidden shadow work.
- Quest 3: the GPU driver's shader compiling no longer competes with the game for the CPU.
- Quest 3: the CPU runs up to 2.05 GHz.
- Capped 90 stays at 90 and drops to an even 45 only when it really can't keep up. Auto steps down and back up more
  reliably.
- Windows: the shake in 90 and 45 FPS modes is gone.
- Spinning things, such as the sun emblems' rays and the Earth Temple's Sun Heads, keep turning smoothly through their
  animation's loop.

**Streaming**
- Streamed headsets (Virtual Desktop, Air Link) get Streaming optimal at the start, with depth on for Virtual Desktop.
  Detect Headset sets the same.

**Stability**
- Fixed a crash when changing floors on the dungeon map.
- Fixed a crash where the old Link's held item was put in a new Link's hand after a load.
- A Skull Hammer strike deep under the floor no longer stops the game.
- Steam Frame: draws are correct in both eyes on the Turnip driver.
- About 20 fixes from the ZeldaWWHDRecomp project, including controller focus, sail flicker, button prompts, the save
  folder in the launcher, the one-screen GamePad, a message hang, walk-through doors and the BGM fade.

**Launcher**
- "Start fresh" keeps your game folder.

## Known issues

- Quest: the first setup is long. Keep the headset charging.
- Steam Frame builds have not been confirmed on the device yet.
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
