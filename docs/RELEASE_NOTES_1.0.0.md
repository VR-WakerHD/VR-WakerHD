# VR-WakerHD 1.0.0: Body VRIK

VR mode by VR-WakerHD (https://github.com/VR-WakerHD/)

**The Legend of Zelda: The Wind Waker HD, in VR.** VR-WakerHD is an unofficial VR version of *The Wind Waker HD*
built on the [ZeldaWWHDRecomp](https://github.com/ZeldaWWHDRecomp/ZeldaWWHDRecomp) native port. You play in first
person at Link's eyes, with head tracking, motion controls and a physical sword, on PC VR (OpenXR) and standalone on
Meta Quest 3 / 3S.

> **No game is included.** You need your own, legally obtained copy of the Wii U game. Setup builds the game on your
> device from your own files; these downloads contain no game code, game data or keys.

**Look down, and you have a body.** 1.0 adds **Body VRIK**: a full body that moves with you, as Link himself or at your
own height. More performance work on the Quest 3 to run more evenly.

## Downloads

| Platform | File |
|---|---|
| Windows PC (x86-64) | `VR-WakerHD-Windows-1.0.0-x86_64.zip` |
| Linux PC (x86-64, glibc 2.35+) | `VR-WakerHD-Linux-1.0.0-x86_64.AppImage` |
| Meta Quest 3 / 3S (standalone) | `VR-WakerHD-Quest3-1.0.0.apk` |
| Steam Frame (SteamOS, arm64) | `VR-WakerHD-SteamOS-aarch64-1.0.0.AppImage` |
| What to install on Linux, per distribution | `required_packages.txt` |

New here? [How to install](https://github.com/VR-WakerHD/VR-WakerHD/blob/main/docs/INSTALLATION.md) ·
[Compatibility](https://github.com/VR-WakerHD/VR-WakerHD/blob/main/docs/COMPATIBILITY.md) ·
[Quest guide](https://github.com/VR-WakerHD/VR-WakerHD/blob/main/docs/QUEST.md) ·
[Tutorial video](https://youtu.be/a98maOC3x24)

## Main feature: Body VRIK

VRIK works out how your whole body is standing from your headset and your two controllers, so no extra trackers are
needed.

### Choose your body

One **Body** setting replaces the old True size, Hide Link's body and Hide Link's arms switches:

| Body | What you see | Good for |
|---|---|---|
| **Body off** (default) | Only your hands and what they hold | A clear view, as before |
| **Toon Link VRIK** | Link's own cartoon body, from his own eye height | Being Link |
| **Real VRIK** | A body with a real person's proportions, at the height you choose | Being yourself in his world |

**How to turn it on:** click the **left stick** in the game to open the VR menu, and pick one under **Body**. It is also
in the launcher, under Settings, Camera and comfort. Then recentre: hold **both stick clicks** for a moment.

### What the body does

- **Turns with you.** Your chest follows your head and hands. Look around and your hips stay put until you turn further.
- **Stands on its own feet.** Feet stay planted while you move over them, and step when you turn or shift your weight.
- **Crouches when you crouch.** Duck, and the knees bend. Looking down doesn't count as crouching.
- **Walks and runs properly**, backwards too, with the knees the right way round.
- **Behaves the same with every item**, whether you hold the sword, the bow, a bomb or nothing.
- **Bends like an arm.** Elbows hang naturally and the wrist and forearm share the twist.
- **Skull Hammer with both hands:** touch the handle with your free hand and hold the grip to take hold of it.

### Choose your height

Body off and Real VRIK have a **Height** setting:

- **Manual** (default): a slider, starting at Link's own height, 1.22 m. Move it to see the world from any height.
- **True Height:** your real height. Hold both arms straight out to your sides for a moment to be measured. Sitting down
  or recentring doesn't change it afterwards.

## Your hands, exactly where they are

- In all three Body modes, your hands are drawn **at your controllers**, whichever way Link faces.
- When an enemy knocks your sword back, your hands no longer swing away behind you.
- With the sword out and no shield equipped, your other hand stays open instead of gripping nothing.
- On ladders, Link's hands stay on the rungs and climb with him.

## Aiming

- **The bow's laser stays one solid line when you turn.** It used to shake back and forth.
- The grappling hook's and boomerang's lasers follow your hand just as steadily.
- The arrow, the laser and the shot all follow the same line.

## Sword

- **Thrusts count as thrusts**, hard or gentle, so Orca's training recognises them. It takes a real push of the arm:
  stepping forward with the sword out doesn't count.
- **Downward chops count as vertical slashes.**
- Leaning into a wall no longer lets your sword reach through it.
- Closing the VR menu with B no longer swings the sword.

## Controls and menus

- "Move where you look" is back in the VR menu. Turn it off to walk the way your left controller points.
- Left-handed: firing the bow now rumbles the hand that fired it.
- The launcher's "Show Launcher in Headset" box is tidier.

## Quest 3 / 3S

- **Smoother motion at 30 fps:** frames now reach the headset evenly, which removes a ghosting some players saw.
- **Smoother turning:** turning with the stick is filled in between the game's frames when the headset has room for it.
- **Less work for the GPU** at the default field of view, and nothing drawn for the GamePad while it is put away.
- **Fewer hitches at the start of play:** graphics prepared during start-up are kept instead of being made again.

## Updating from 0.9.0

Your settings are kept. To reset them, use the **Reset Settings** button in the launcher. **Choose your Body once** after updating, even if it already shows the one you want. Then:

- **If you used True size,** set **Height** to True Height, or move the Manual height slider to your height. Otherwise you
  start at Link's 1.22 m.
- Recentre with both stick clicks.

## Everything in VR-WakerHD 1.0

New to VR-WakerHD? This is what has been built since the first release:

- **The whole game in first person**, or third person at the click of a stick, with events and cutscenes in VR.
- **A physical sword and shield:** swing, thrust and block with your own arms. The blade and your hands push enemies and
  objects, and shields deflect you.
- **Every item by hand:** draw the bow, throw bombs, aim the hookshot and boomerang, fan the Deku Leaf, and conduct the
  Wind Waker.
- **The item wheel, picked by hand**, and your last item over your shoulder.
- **The Wii U GamePad as a tablet** you carry on your body and touch.
- **Cyclos Hands:** become a giant over the Great Sea, and pick up Link and his boat.
- **Sailing** with several camera views.
- **Windows, Linux, Meta Quest 3 / 3S and Steam Frame**, with 4K textures and mods.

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

https://github.com/VR-WakerHD/ZeldaWWHD-TextureStudio/releases/tag/v0.1.0

## License and credit

The VR mode is **GPL-3.0-or-later with a credit term**: if you share it, changed or not, keep the credit **"VR mode by
VR-WakerHD (https://github.com/VR-WakerHD/)"** in the source and where users see it. The original port's code stays
**MPL-2.0**. Built on [ZeldaWWHDRecomp](https://github.com/ZeldaWWHDRecomp/ZeldaWWHDRecomp). The game itself belongs to
Nintendo; this is an unofficial fan project.
