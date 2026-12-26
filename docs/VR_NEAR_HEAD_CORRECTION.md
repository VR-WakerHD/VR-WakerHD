# Near-Object Head Correction

Asked for 2026-12-24: "Near-Object Head Correction, build both and put the cheaper one on by default for quest 3".

**The report:** a Quest 3 player at 90 Hz, 30 fps, frame synthesis off: the picture shakes when they look around;
walking and stick turns are smooth.

**The likely cause (not proven on that headset):** at 30 fps each game picture is shown on three refreshes (four at
120 Hz). The headset turns the picture to the head on each one, but turning a head also moves the eyes sideways, which it
leaves out. Far things are smooth at 90; near ones (the hands, the sword, close walls) step at 30.

**What it does:** while the head moves, one more version of the finished picture is drawn, for the last refresh of its slot
(the third at 90 Hz, the fourth at 120), with near things where the eyes will be then; Link's hands' layer the same way.
When that refresh is sent the last picture again, as it already was, it shows this version.

**It sends nothing itself.** The slot hold (a picture ready early) and the stick turn's fills send as before; only what they
show changes. With no such send, the picture stays as it was: nothing is gained on that one. In a Quest 3S log at 90 Hz
about 56-82 % of pictures had one (estimated). Simulated at those shares: near jumps 21-32 % smaller
on average (41 % if every picture had one); the largest jumps stay, on the pictures without one.

| `vr.nearHeadCorrection` | |
|---|---|
| `basic` | the cheaper one (`grid` until 2026-12-24, still read): a 64x64 grid moves the picture, one read a pixel |
| `full` | each pixel searched in the depth: cleaner edges, more GPU time |
| `off` | the default on every headset; nothing of it runs |

A settings file key only: its F1 > VR option was taken out the day it was added (2026-12-24, below), and a save from before
that (settings format under 40) goes to off.
On any headset since 2026-12-24 (the owner: blocked by the setting, not in the code; a Quest 3 or 3S only before). It needs
the game to draw fewer frames than the headset shows, so on a PC Capped 30 or Capped 45 (or Auto Mode while slow); at the
headset's full rate it draws nothing. When frames are sent is not changed on any headset.

**Pacing (the owner, 2026-12-24: "if our frame pacing isnt the same we are going to cause more stutter"):** the first
version sent a frame for each refresh while the head moved, under a planner and a GPU cutoff, for about 82 % fewer jumps.
Taken out before any headset run. Sending from the end-frame thread was designed and rejected too. Why, from past fixes:
- 2026-11-12: sends slipped in took the game frames' refreshes, 147 missed in 10 s
- 2026-11-18: the wait on the end-frame thread, removed the same day (PC)
- 2026-11-26: a fixed count of sends, 18 fps on a Quest 3S
- 2026-12-13: sends met the record worker at the queue's lock, about 10 % of frames early and 10 % late

What is left that can cost time: the GPU's one extra pass an eye (and the hands'), acquiring its image, and the depth noted
as for frame synthesis. The GPU time also counts in the stick turn's planner, which may give a fill fewer in a scene near
the GPU's limit. A head held still (under 0.8 mm of eye movement) draws nothing.

**Off by default (2026-12-24, the owner).** Head movement smoothing "felt like it was fighting with your headset, moving
your head back to its old location", and this is the same method. Simulated (a thing 0.5 m away, 70 % of pictures with a
version): the jumps smaller in all while looking round (72 to 52), but no smaller at worst when the head turns straight
back, and a few more small ones back and forth when it stops or turns back suddenly, as the prediction overshoots.

**Tried in a headset (2026-12-24, the owner, SteamVR at 90 Hz, Capped 30, a PC): "worse for me on than with it off".** Not
lag: 300 pictures and 600 fills in 10 s, none late in the clean stretch, the GPU 10-12 % busy. Likely why (not proven):
only the last of a picture's three refreshes is corrected, so near things step out on the second and are pulled back on the
third, 30 times a second, for a drift one way and a reset without it. The simulation counted smaller jumps as better; the
eye did not. Correcting every refresh is the removed Head movement smoothing again, at about twice the cost.
The player's shaking has no fix; that near things' drift is its cause was never confirmed.

**Its cost (2026-12-24, asked for: cut it):** estimated 1.5 to 2.5 ms a picture on a Quest 3, nearly all of it pixels filled.
Multiview would not help: both eyes are already one pass into one image, one draw each.
- Kept: the grid's points shared by an index buffer, 4,225 worked out a draw, not 24,576. The same picture to the last
  value on 60 made-up scenes (a PC's GPU). Its time on a PC the same; what a Quest gains is not known, 0.1 to 0.2 ms guessed.
- Tried and left out: not drawing the empty cells of his hands' layer (a third of the pixels at 70 %). The same picture,
  but 4 times slower on the PC (0.056 ms a draw for 0.013): finding out that a cell is empty reads as much as filling it.

**Not the removed "Head movement smoothing" (2026-12-03, worse at 30 fps):** that one left the hands' layer out, read the
picture before its sharpening (real and made frames looked different), switched off with any walk or stick turn, and
drew and acquired on each refresh. This one covers the hands, reads the sharpened picture, stays on, and draws once a
game frame, never on a send.

**Checked:** `near_head_test` (the decisions); the four shaders compiled to SPIR-V and run on a PC's GPU on a scene with a
known answer. **Not checked:** a Quest build, its GPU cost there, any headset.

**Known limits:** things without depth (the handheld GamePad drawn in the eyes' picture, water, smoke) move with what is
behind them; `basic` stretches the background a little beside a near edge. Nothing changes for far things.
