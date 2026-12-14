# Controls

Input comes from the SDL3 gamepad, the keyboard and the mouse, merged into one Switch controller (`runtime/input.c`). Buttons are ORed; each stick takes the source with the larger deflection. Keys and mouse buttons count only while the game window is in the foreground. `XC3_PAD_NUMBER` (`pad_number`, the *Controller* row on the Controls tab, read at start) selects which connected gamepad this game uses: `0` (Automatic) uses the first connected gamepad, `1`–`8` pins the game to that gamepad and keeps reading it while the window is unfocused (for two copies on one PC). `XC3_INPUT=none` disables both (automated runs). `XC3_*` settings can also be set in `xc3.ini` next to `xc3.exe` (`input = none`, `motion = 0`, `rumble = 0`); the environment overrides the file. `XC3_RUMBLE_STRENGTH` is the rumble strength in percent (0 to 300, default 130; 0 is the same as `rumble = 0`). `XC3_RUMBLE_CURVE` is the exponent applied to the amplitude before the strength (0.2 to 1.5, default 0.6; lower makes weak pulses stronger, 1 is linear). `XC3_RUMBLE_TRIGGERS=1` also drives the impulse triggers of an Xbox pad.

`XC3_PAD_LAYOUT` (`pad_layout`, the *Button layout* row on the Controls tab, live) picks which face button is Switch A:

- `nintendo`: by position, as on a Switch (the table below).
- `xbox`: south A, east B, west X, north Y, as an Xbox pad labels them; on a PlayStation pad cross is A, circle B, square X, triangle Y.
- `auto` (default): `nintendo` for every pad. XC3 lays out its art palette (and confirm and back in its menus) by where the Switch buttons sit, so a label mapping puts the arts on the wrong buttons.

Under `xbox`, `runtime/palette.c` redraws the game's button diamonds to match, as the archive is read (nothing is written to disk): the battle palette puts the talent art (A) at the bottom, B right, X left and Y top, with the same for the master arts on the left, the Interlink palette, the three-art palette (`menu/image/mnu414_cont06.wilay`) and the shortcut menu's button cross (`mnu501_cont01.wilay`). The battle HUD (`mnu417_cont01.wilay`, DLC 3's copy when it is installed) is read once, after the title screen, so a layout change moves the diamonds at the next start; the controls themselves change at once. The log names each file it moved (`palette: ... moved to the xbox layout`).

The log names the layout in effect (`input: gamepad layout ...`); the menu shows it under *Automatic*.

The native face-button artwork follows the physical bindings and `XC3_PROMPTS` (*Button prompts* on the Controls tab). Choose `switch`, `xbox`, `playstation`, or `auto` to follow the pad's SDL button labels. The game applies changes when it next loads the button atlas.

Menu footers and the battle Arts palette update as you switch devices or change bindings. They show the active key, mouse button or chord, including `[Shift+1]` for the default first Fusion Art. Gamepads use their reported face labels, PlayStation shapes and family-specific shoulder names where available. Other buttons use their physical names.

| Switch | Gamepad (by position, Nintendo layout) | Keyboard and mouse |
|---|---|---|
| Left stick | left stick | W A S D |
| Right stick | right stick | mouse; arrow keys as a second source |
| Y | west | left mouse button / Y |
| ZL | left trigger (over 50%) | right mouse button, Z |
| ZR | right trigger (over 50%) | F, X |
| X | north | Space |
| B | south | Left Shift |
| A | east | E |
| L | left shoulder | Q |
| R | right shoulder | R |
| Left stick click | left stick click | Left Ctrl |
| Right stick click | right stick click | C |
| D-pad left, up, right, down | D-pad | 1 2 3 4 |
| Plus | Start | Tab |
| Minus | Back | M |

Esc is unbound in the game; it opens the settings menu. Z and X duplicate ZL and ZR so menu pages turn with two neighbouring keys; the menu tabs (L, R) are Q and R. The mouse wheel zooms the camera (ZL with the right stick). The bindings are the tables of `input_map` in `runtime/input_map.c`: the keys (platform-neutral key ids) and one gamepad table per layout (gamepad inputs by position); `runtime/input.c` and the window backend translate keyboard, mouse and SDL buttons.

## MMO controls

Select **MMO** (default) or **Classic** on the Controls tab, or set `kbm_style` in `xc3.ini`. Classic uses the table above.

| Input | Does |
|---|---|
| W, S / A, D | Move forward/back or strafe. Navigate menus or pan the Map and Affinity Chart. |
| Drag left or right mouse button in the field | Rotate the camera. Release to restore the cursor. |
| both mouse buttons held in 3D world | run forward |
| Space | jump in the field |
| Mouse wheel | Zoom the field camera or map. In menus, scroll lists, turn pages or adjust the selected time or level. |
| Shift + mouse wheel | adjust camera height in 3D world |
| PageUp / PageDown | page focused list scrollbars up / down |
| Left / middle / right click in menus | Accept / alternate accept / back. Drag scrollbars, sliders, maps and the clock hand. On the Map, click a landmark to center it and click again to travel. Hold the crafting prompt to craft. |
| 1–3 / 4–6 | Battle Arts bound to B / Y / X and D-Up / D-Right / D-Down. In a Chain Attack, choose a fighter and press its displayed Art 1–3 binding. |
| Shift + 1–6 | Fusion Art (`ZR` + corresponding art) |
| Q / E | Interlink (`D-Left`) / Talent Art (`A`); in menus: prev / next tab or character (`L` / `R`) |
| Tab / Shift + Tab | cycle target forward (`R`) / reverse (`L`) |
| ALT + 1–6 / ALT + scroll | switch to or cycle controlled party member (SP: absolute party order; MP: player's assigned characters) |
| CTRL + 1–4 | Party Tactics: Focus Target (`ZL+Up`), Fusion First (`ZL+Right`), Follow Leader (`ZL+Down`), Combo Route (`ZL+Left`) |
| F / G | Interact / Revive (`A`) & Menu Accept (1) / Camera Attention (`ZR`) & Menu Accept (2) |
| Z / T | Combat Dash (`R3`) / Chain Attack (`Plus`) in battle |
| M / R | toggle the overlay map / auto-run. Auto-run continues while the window is unfocused. Press R again or move to stop. Hold RMB to steer with the camera or LMB to look around. |
| P or Mouse Back | menu Plus action, including Pin Items |
| Esc / B | Pause (`Plus`) / Main Menu (`X`); `F1` opens and closes the settings menu |
| J / O / Y / C / ' / ; / ] / I / K | Direct shortcuts to Quests, Area Map, Route Guide toggle, Characters (also Menu Back in menus), Training Drills, Tips, Options, Items, and Save |

Every MMO action (movement, arts, combat, menu navigation, and direct shortcuts) is rebindable via `mmo_bind_<action>`
lines in `xc3.ini` and the *Controls* tab of the `F1` menu (`XC3_MMO_BIND_*`). A gamepad works alongside either scheme.
The native menu footer shows the current key, mouse button, or controller binding. Click or hold a footer action to use it.
Click a field battle Art to use it, or an enemy row to target it. The fusion modifier also applies to mouse clicks.
In a Chain Attack, click an order card and use the Art bindings to choose the attack.

## Window keys

| Key | Gamepad | Action |
|---|---|---|
| F1 (also Esc in classic mode) | Minus and Plus together | open or close the settings menu; the game gets no input while it is open |
| F10 | L3 + R3 (both stick clicks) | performance overlay: off, frame rate, full panel |
| F11 | | borderless fullscreen on or off, saved to `xc3.ini` |

The Minus+Plus combo never reaches the game. In the menu the arrow keys, the D-pad or the left stick move, Enter or A selects, Q and E or L and R switch tabs, Esc or B goes back (Switch button names, as in the table above).

## Remapping

The *Controls* tab of the settings menu lists, under the button layout, every Switch button and the eight stick directions the keys drive (movement and camera), each with two key cells and a controller cell. Select a cell, press A or Enter, then press the new key, mouse button or controller button; Esc or five seconds without a press cancel, and a controller button cancels a key cell. Delete, Backspace or X clears the selected cell. A key another action has moves to the new one (the description names the action it left); a controller button swaps with the one it replaces. A remapped controller button is physical: from then on the face buttons (A B X Y) stay where they are in both layouts, until the buttons are put back as the layout in use has them or *Reset all buttons* is chosen. F1, F8, F10, F11 and Esc cannot be bound (the menu, the flight recorder and the window keep them). Punctuation keys are named by their place on a US keyboard; the menu shows the character the keyboard layout in use puts there.

The tab writes `xc3.ini` lines, one per Switch button or stick direction: `bind_<button> = <entry>, <entry>, ...`. The button is `A B X Y L R ZL ZR PLUS MINUS LEFT UP RIGHT DOWN LCLICK RCLICK`, or a stick direction `LSTICK_LEFT LSTICK_UP LSTICK_RIGHT LSTICK_DOWN` (movement, W A S D by default) and `RSTICK_...` (camera, the arrow keys). An entry is `pad:<name>` or `key:<name>`:

- pad names: `south east west north l r zl zr start back lstick rstick dpad_left dpad_up dpad_right dpad_down` (`zl`, `zr` are the triggers)
- key names: `a` to `z`, `0` to `9`, `f2` to `f7`, `f9`, `f12`, `num0` to `num9`, `space tab enter backspace lshift rshift lctrl rctrl lalt capslock insert delete home end pageup pagedown up down left right`, `num_add num_sub num_mul num_div num_decimal`, `minus equals lbracket rbracket semicolon apostrophe comma period slash backslash grave`, `mouse_l mouse_r mouse_m mouse_x1 mouse_x2`
- `key:default` and `pad:default` keep that part's defaults (`pad:default` is each layout's own button).
- `none` leaves the button unbound.

A line replaces every default of that button, pad and keyboard, so list the keys you still want or use `key:default`. Pad names are physical positions, so a line means the same in both layouts and replaces the layout's own button for that Switch button. Stick directions take keys only: the controller's sticks and the mouse camera always work. Buttons without a line keep the table above. Names are case-insensitive. An invalid entry logs one `input: bind ...` line and is skipped; a line without a valid entry changes nothing. The `XC3_BIND_<button>` environment variables work like any other setting. A changed line applies at once (`runtime/input.c` builds the tables again at its next poll).

A pad that reports its face buttons swapped (A/B and X/Y, as some GuliKit models do) is fixed with:

```
bind_A = pad:south, key:E
bind_B = pad:east, key:lshift
bind_X = pad:west, key:space
bind_Y = pad:north, key:mouse_l, key:y
```

## Mouse camera

The field, battle and ship cameras use raw mouse movement and respect XC3's inversion, pitch limits and target lock.
Set `XC3_MOUSE_SENS` from 0 to 10 (default 1). Higher values turn faster. Zero disables mouse look and drag capture.
The cursor stays free in both styles: hold the left or right mouse button in the field and drag to turn the camera.
The cursor is hidden during the drag and returns where it was. Losing focus, opening a menu, F11, or moving or
resizing the window ends the drag.

The stick direction bits (`StickLLeft` to `StickRDown`) are derived from the sticks at 50% deflection. A gamepad plugged in later is picked up within one second; with none connected the log says `input: no gamepad`.

## Scripted input

`XC3_INPUT_SCRIPT=<file>` replays presses. It is ORed with real input and still applies under `XC3_INPUT=none`. One event per line, `#` starts a comment:

```
<frame> <button> [hold_frames]            # A B X Y L R ZL ZR PLUS MINUS LEFT UP RIGHT DOWN LCLICK RCLICK; hold defaults to 4
<frame> LSTICK|RSTICK <x> <y> [hold_frames]   # -32767..32767, up is +y
@<ms> <button> [hold_ms]                  # timed on the world clock
@<ms> LSTICK|RSTICK <x> <y> [hold_ms]
```

`<frame>` counts 60 Hz ticks of game time since the first frame (presented frames at 60 fps), so the title menus get the presses at the same game time at any frame limit. `@<ms>` counts milliseconds of the world clock: game time stepped since the end of the first save load (the player leaves the title screen's origin), so a timed event lands at the same game time at any frame rate and load length. A later load, such as fast travel, still shifts what follows. In a script with timed lines the untimed ones stop when the world clock starts, as the load ends at another tick in each run. Each event logs once (`input: script frame N tick T: A`). `tools/input/load_save.txt` loads the first save from the title screen: it presses A every 2.5 seconds until the world clock starts, so a cold start that shows the title late still loads. `tools/input/field_bench.txt` does the same and then walks and turns the camera for about three minutes, the input of the frame time measurements.

`XC3_INPUT_RECORD=<file>` (`input_record` in `xc3.ini`, or Input recording in the menu) writes the merged input in the same format, one line per button press and per stick segment: events before the world clock starts by tick, the rest timed; a button or stick held when the world clock starts is cut there and goes on as a timed event. The file replays as a script, which makes it the repro to attach to a bug report.

## Map-jump tour

A test tool that reaches the field of every region without anyone playing (`runtime/tour.c`, ported from Lucky7). `tools/tour_list.py` writes the destinations, every landmark's Skip Travel jump, from the extracted RomFS:

```
.venv-py314\Scripts\python tools\tour_list.py build\extracted\upd\romfs > build\upd\tour.txt
```

`XC3_TOUR=<list>` then jumps to each line in turn: it waits for the load (`XC3_TOUR_WAIT` seconds at least, default 25), saves `tour_<jump id>.png` in `XC3_TOUR_OUT` (default `tour`), turns the camera for 8 seconds and logs the frame rate of that turn (`tour: line N, jump J: F fps while turning`). The first jump waits `XC3_TOUR_START` seconds (default 60), until the world is shown and while no story event plays, so start from a save past the opening (`XC3_INPUT_SCRIPT=tools/input/load_save.txt`): during the opening's story chain the game ignores a jump, and a forced one crashed the renderer. `XC3_TOUR_FROM` and `XC3_TOUR_COUNT` pick lines. The game exits after the last one. After a jump the tour stops waiting for the field flag, which a jump to a shown field leaves clear, and goes by the load and `XC3_TOUR_WAIT` alone.

A tool outside the game can ask for one such jump: it writes the landmark's formation hash (`SYS_MapJumpList` FormationID) to the exe's variable `tour_jump_formation`, then the map to `tour_jump_map`. The next world tick with the field shown, no story event and no battle makes the jump, logs `tour: Skip Travel to map M, landmark formation F, asked from outside the game` and clears `tour_jump_map`. Test bots use it for landmarks that their player has discovered.

The tour records every pipeline and shader variant it meets in `pipeline-keys.bin` and `shader-answers.bin` next to the exe. `tools/pipeline_list.py merge --keys <pipeline-keys.bin>... --answers <shader-answers.bin>...` adds them to the lists the setup ships (`tools/data/pipeline-keys-xc3-3.0.0.bin.gz`, `tools/data/shader-variants-xc3-3.0.0.bin.gz`): `tools/prepare_shaders.py` translates the variants at install and appends the pipelines to the install's `pipeline-keys.bin`, which the boot prewarm builds, so a first visit meets its pipelines built. Neither list holds game code: a record is Vulkan state and shader hashes. Played installs merge the same way.

## RenderDoc capture (blocked)

`XC3_RDOC=<frame>[,...]` (`runtime/rdoc_win.c`; `XC3_RDOC_DIR`, `XC3_RDOC_DLL`) loads RenderDoc before `vkCreateInstance`. RenderDoc hides `VK_EXT_external_memory_host`, which the back end requires for guest pool imports (`runtime/vk_memory.c`), so device creation fails under it. A capture needs a copy-based pool fallback first.
