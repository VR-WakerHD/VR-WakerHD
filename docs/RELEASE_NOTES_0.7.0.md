# VR-WakerHD 0.7.0

VR mode by VR-WakerHD (https://github.com/VR-WakerHD/)

**The Legend of Zelda: The Wind Waker HD, in VR.** VR-WakerHD is an unofficial VR version of *The Wind Waker HD*
built on the [ZeldaWWHDRecomp](https://github.com/ZeldaWWHDRecomp/ZeldaWWHDRecomp) native port. You play in first
person at Link's eyes, with head tracking, motion controls and a physical sword, on PC VR (OpenXR) and standalone on
Meta Quest 3 / 3S.

> **No game is included.** You need your own, legally obtained copy of the Wii U game. Setup builds the game on your
> device from your own files; these downloads contain no game code, game data or keys.

0.7.0 puts the **GamePad in your hands** as a tablet you can touch, turns you into a giant with the **Cyclos Hands**,
and lets you **pick items with your hand** on the item wheel.

## Downloads

| Platform | File |
|---|---|
| Windows PC (x86-64) | `VR-WakerHD-Windows-0.7.0-x86_64.zip` |
| Linux PC (x86-64, glibc 2.35+) | `VR-WakerHD-Linux-0.7.0-x86_64.AppImage` |
| Meta Quest 3 / 3S (standalone) | `VR-WakerHD-Quest3-0.7.0.apk` |
| Steam Frame (SteamOS, arm64) | `VR-WakerHD-SteamOS-aarch64-0.7.0.AppImage` |
| What to install on Linux, per distribution | `required_packages.txt` |

New here? [How to install](https://github.com/VR-WakerHD/VR-WakerHD/blob/main/docs/INSTALLATION.md) ·
[Compatibility](https://github.com/VR-WakerHD/VR-WakerHD/blob/main/docs/COMPATIBILITY.md) ·
[Quest guide](https://github.com/VR-WakerHD/VR-WakerHD/blob/main/docs/QUEST.md) ·
[Tutorial video](https://youtu.be/a98maOC3x24)

## New features and how to use them

### The Tablet GamePad, in your hand

The Wii U GamePad is now a real object you carry: the **Tingle Tuner v.2.0**, a wooden tablet with the game's own
touch screen.

1. **Take it out:** with nothing in Link's hands, reach a hand onto your body (chest, stomach, side, waist, hip or
   thigh; your lap too when you sit). Press the **grip** and pull the hand away a few centimetres. Either hand works.
2. **Hold it:** it stays in that hand, so you can relax the grip. It moves only with your hand.
3. **Touch it:** put your other hand's index finger on the screen. A red pointer shows where you touch. Tap an item,
   open the map, or drag an item onto X, Y or R, as on the Wii U.
4. **Put it away:** bring it back to your body (not your lap) until the controller buzzes, then press the **grip**. Or
   press the **trigger** of the hand holding it, from anywhere.

It works in first person, on the King of Red Lions' neck and in the boat's Free Roam Camera. Taking out the sword or an
item puts it away. Menus opened with the menu button still show on the floating panel. Settings: "GamePad screen in the
headset" and "Handheld size" in the VR menu.

### Cyclos Hands: God mode

Become a giant over the Great Sea, with two glowing hands of your own that pick up Link and his boat.

1. **Go to the Free Roam Camera:** while sailing, click the **right stick** until you are in it.
2. **Turn the hands on:** press **both grips together**. Press both again to turn them off.
3. **Point:** point an open hand at Link or the boat. A glowing ray shows what you are about to grab.
4. **Grab:** hold that hand's **grip** to pull it into your hand. Some small things at sea (bombs, pots, small rocks,
   barrels) can be grabbed too.
5. **Throw:** swing your arm and let go of the grip. Link can ride the boat while you carry it.
6. **Slap and thrust:** swing an open hand through the boat to slap it sideways, or push an open hand forward to shove
   it away.
7. **Look around:** the **right stick** turns your view while the hands are on.

Size, opacity, grab distance, throw strength and how easy it is to select, slap and thrust are in the VR menu under
"Cyclos Hands". They work only in the Free Roam Camera.

### A better item wheel, chosen by hand

No more stepping round the wheel with the stick.

1. **Open it:** with nothing in Link's hands, hold the **sword hand's trigger**.
2. **Choose:** move that hand over an item. Whatever your hand covers as you see it lights up, with a tick in the
   controller. You don't have to reach far.
3. **Take it out:** let go of the **trigger**. The lit item goes on X (you can change the button) and Link takes it out.
4. **Cancel:** let go with your hand in the middle or away from the wheel, or click the right stick.

**Right stick up / down** changes the page (Items, Spoils Bag, Bait Bag, Delivery Bag). "Choose items by hand" in the
VR menu turns it off.

**Also new: your last item, over your shoulder.** Reach over your **shield hand's shoulder** and hold the **grip** for a
moment: the last item you used comes out again.

### Quest 3 and 3S: built for your headset

- Setup now builds the game with **PGO** (tuned by a recording of real play) and **ThinLTO** (optimized across the
  whole game). If your headset can't use either one, setup falls back to the normal build by itself.
- "Optimizing the game..." is one long step with nothing to show. Leave the headset on and charging.
- New defaults: 90 Hz with Capped 30 FPS, field of view 75%, frame synthesis Auto, and the sun's shadow map off. All can be changed in the settings.

## Fixes

**Items and weapons**
- The hookshot, grappling hook and boomerang work again after a roll.
- On the boat, pushing the right stick down while aiming the bow changes the arrow type, as on land.
- The arrow sits correctly on the bow.
- The sword and the shoulder item come out more reliably when your hand is out of the cameras' view.

**Graphics**
- The fire jets in Dragon Roost Cavern are visible again.
- Disable heat haze hides only the haze, not other effects.
- The desktop window shows the VR view again (it stayed black for some players), on Windows, and on Linux with NVIDIA.
- Text in the VR pictures shows on Quest.

**Performance and stability**
- Link's hands layer is drawn once for both eyes, and the game's particles are drawn in fewer calls.
- On Quest, the game and the renderer overlap more of their work, and the game's worker no longer wastes a core waiting.
- Taking the headset off on Quest no longer keeps drawing in the background.
- The chosen refresh rate is asked for again when the headset wakes or the game returns.
- After an update, the game no longer starts an older build kept in its cache.

**Launcher**
- "Start fresh" clears everything, including the launcher's own settings.
- Quest 3 and Quest 3S are told apart, with a headset override.

## Known issues

- Quest: the first setup is long, and the new optimizing step adds to it. Keep the headset charging.
- Cyclos Hands work only in the boat's Free Roam Camera. A thrown boat ignores islands and lands on the sea.
- Steam Frame builds have not been confirmed on the device yet.
- Streaming headsets (Virtual Desktop, Air Link): turn on Streaming optimal, try 90 Hz with Capped 45 first, and use a
  cable if you can.
- True size: in low doorways and ceilings the view can reach through the ceiling, so duck if you're tall.

## Special thanks

Special thanks to [legaiaflame](https://www.youtube.com/@legaiaflame), Collaborator and Game Tester, for the
**Tablet GamePad design** and for the collaboration on this release.

## License and credit

The VR mode is **GPL-3.0-or-later with a credit term**: if you share it, changed or not, keep the credit **"VR mode by
VR-WakerHD (https://github.com/VR-WakerHD/)"** in the source and where users see it. The original port's code stays
**MPL-2.0**. Built on [ZeldaWWHDRecomp](https://github.com/ZeldaWWHDRecomp/ZeldaWWHDRecomp). The game itself belongs to
Nintendo; this is an unofficial fan project.
