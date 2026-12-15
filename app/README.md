# Cube app

Renderer in C++20 using Vulkan, GLFW and GLM. Builds with CMake on Linux, the
Raspberry Pi, Windows and macOS.

- Sources: every `.cpp` under `src/` is built (new files are picked up automatically).
- Shaders: GLSL under `shaders/` (`.vert`, `.frag`, `.comp`, `.geom`) is compiled to
  SPIR-V and copied to `shaders/` next to the executable.
- Output: `outputs/release/` or `outputs/debug/` (git-ignored).

## Linux / Raspberry Pi / WSL

Install the tools and libraries (once):

```
sudo apt install -y g++ make cmake git pkg-config libvulkan-dev vulkan-tools \
    glslang-tools vulkan-validationlayers mesa-vulkan-drivers libglfw3-dev libglm-dev \
    libdrm-dev
```

`libdrm-dev` is optional: without it the app builds with only the window mode.

Configure (once per build type), then build with `make`:

```
cmake -S . -B outputs/build-release -DCMAKE_BUILD_TYPE=Release
make -C outputs/build-release -j      # outputs/release/cube

cmake -S . -B outputs/build-debug -DCMAKE_BUILD_TYPE=Debug
make -C outputs/build-debug -j        # outputs/debug/cube
```

Run from the output directory, so the app finds `shaders/`:

```
outputs/release/cube
```

Clean with `rm -rf outputs`.

Models go in `res/`. The ones there come from the ufbx test data
(https://github.com/ufbx/ufbx, `data/`): `test.fbx` is
`blender_293_barbarian_7400_binary.fbx`, `character.fbx`
`maya_kenney_character_7700_binary.fbx`, `slime.fbx`
`maya_slime_7500_binary.fbx` and `sausage.fbx`
`blender_279_sausage_7400_binary.fbx`. The app shows the first one
alphabetically, or the one given, and the menu offers all of them:
```
app/outputs/debug/cube
app/outputs/debug/cube app/res/test.fbx
```
It looks for `res/` next to the program, then two folders up (`app/res` when
run from `outputs/<config>`).

In a desktop window the big view on the left is the cube as it looks: only
what the three panels show, inside the outline of its body. Press V to see the
scene underneath instead (the whole model, the walls and the panels'
outlines); a monitor on the Pi shows the cube as it looks. The
column on the right shows each panel's picture, turned as it's mounted: LEFT,
TOP, RIGHT from the top. Drag with the right mouse button to move the eye.
The left button touches the TOP panel when pressed on it, either in the big
view or on its tile (the middle one), so the menu below works there too.
Pressed anywhere else, it does nothing. The menu shows in both places, laid
onto the panel's glass in the big view.

## Headless Raspberry Pi (no desktop)

Without a desktop (`DISPLAY` and `WAYLAND_DISPLAY` unset, e.g. over SSH) the app
draws straight onto every connected screen through KMS: HDMI and the MIPI panel.
`--kms` / `--window` force one mode or the other.

```
sudo usermod -aG video,render,input $USER    # once, then log in again
cd outputs/release && ./cube
```

- By default HDMI-A-2 shows LEFT (+x) and HDMI-A-1 shows RIGHT (-z), turned
  270 degrees (90 clockwise); DSI-2 (the top panel) is turned 180 degrees. Other
  square screens get the faces left over (TOP, +y) and any
  other screen (a monitor) shows the overview. Change the defaults in
  `kDefaultFaces` / `kDefaultRotations` in `src/main.cpp`. The start-up output
  lists which screen shows what.
- `--identify` shows each screen's face and connector name instead of the scene,
  with an arrow to the corner the three panels share: mount each panel so all
  three arrows meet there. Fix the order with the connector names it shows:
  `./cube --identify --top DSI-1 --left HDMI-A-1 --right HDMI-A-2`
  (then the same options without `--identify`).
- `--rotate <screen>=<degrees>` turns a screen's picture 90, 180 or 270 degrees
  counter-clockwise, for a panel mounted that way, e.g. `--rotate DSI-1=180`.
- Touching the TOP panel draws a yellow ring around each finger, and the
  output logs each touch starting (with its pixel position) and ending. The
  touchscreen needs the touch driver in `../mipi-driver` and read access to
  `/dev/input` (the `input` group above). A ring should sit under the finger.
  If it's mirrored or swapped, flip the touch axes in the overlay
  (`touchscreen-inverted-x` etc., see `../mipi-driver/README`). The device and
  screen are `kTouchDevice` / `kTouchScreen` in `src/main.cpp`.
- Swiping on the TOP panel from its far corner (the one opposite the corner
  the three panels share) toward the middle pulls down a menu that fills the
  panel, drawn level for someone looking at the cube from the front. The pull
  can start up to a third of the way across the panel from that corner
  (`kGrabZone` in `src/ui/pull-down-menu.cpp`). It follows the finger and
  snaps open or closed when you let go. Pull it back up, or tap CLOSE, to
  close it.
  - MODEL lists every `.fbx` file in `res/` (five at a time, MORE for the
    next five); tap one to show it.
  - ANIMATION lists the model's animations by name; tap one to play it.
  - WI-FI (showing the network joined now) lists the networks around,
    strongest first, three at a time. Tap one to join it: a secured one asks
    for its password on an on-screen keyboard (?123 for digits and
    punctuation, SHIFT for one capital). OTHER NETWORK is for one that
    doesn't announce its name. The network is saved, and the Pi rejoins it
    by itself after a reboot. This goes through NetworkManager (`nmcli`),
    which Raspberry Pi OS Bookworm uses, and needs two things set up once:
    - The Wi-Fi country, or the radio stays off: `sudo raspi-config nonint
      do_wifi_country US` (your country's code).
    - Permission to change networks, which polkit (like SHUT DOWN below)
      refuses an app running over SSH or as a service:
      ```
      sudo tee /etc/polkit-1/rules.d/50-cube-wifi.rules <<EOF
      polkit.addRule(function(action, subject) {
          if (action.id.indexOf("org.freedesktop.NetworkManager.") == 0 &&
              subject.user == "$USER") return polkit.Result.YES;
      });
      EOF
      ```
    Without it the networks are still listed, but joining fails with "Not
    allowed: needs the polkit rule". `nmcli device wifi list` and
    `journalctl -u cube` help when something doesn't work.
  - SHUT DOWN (tap it twice) quits and powers the Pi off with `systemctl
    poweroff`. That works for the user logged in on the Pi's own console.
    Over SSH or as a service, polkit refuses it unless a rule allows it.
    Once, as the user the app runs as (takes effect at once):
    ```
    sudo tee /etc/polkit-1/rules.d/50-cube-poweroff.rules <<EOF
    polkit.addRule(function(action, subject) {
        if (action.id.indexOf("org.freedesktop.login1.power-off") == 0 &&
            subject.user == "$USER") return polkit.Result.YES;
    });
    EOF
    ```
    Check with `systemctl poweroff` over SSH: it should power off without
    asking for a password. (Polkit before 0.106, e.g. Bullseye, ignores
    `.rules` files and needs a `.pkla` file instead.)
- Nothing else may be driving the screens: stop the desktop first if one is
  running (`sudo systemctl stop lightdm`). The console comes back on exit (Ctrl+C).
- Each screen line in the output says whether the GPU writes into the screen's
  buffers directly, or the CPU copies each frame (slower, used if sharing the
  buffers with the GPU fails).

### Starting at boot

`cube.service` runs the app on the screens at every boot, as your user. The Pi
has to boot to the console (no desktop holding the screens):

```
sudo raspi-config nonint do_boot_behaviour B1     # boot to the console, no desktop
cd outputs/release
sed -e "s|@USER@|$USER|" -e "s|@DIR@|$PWD|" ../../cube.service | sudo tee /etc/systemd/system/cube.service
sudo systemctl daemon-reload
sudo systemctl enable --now cube                   # starts now, and at every boot
```

- `journalctl -u cube -f` shows its output, `sudo systemctl stop cube` stops it
  (until the next boot), `sudo systemctl disable --now cube` stops it for good.
- After rebuilding, `sudo systemctl restart cube` runs the new build. Moving
  the build means installing the service again (the path is in it).
- If it crashes, it starts again after 3 s. QUIT/SHUT DOWN from the menu don't
  restart it.
- SHUT DOWN needs the polkit rule above: a service isn't a console login.

## Windows

Needs Visual Studio 2022 with C++ and the Vulkan SDK. GLFW and GLM are
downloaded by CMake.

```
winget install Kitware.CMake KhronosGroup.VulkanSDK
```

Open a new terminal after installing the Vulkan SDK so `VULKAN_SDK` is set. Then:

```
cmake -S . -B outputs/build
cmake --build outputs/build --config Release   # outputs/release/cube.exe
cmake --build outputs/build --config Debug     # outputs/debug/cube.exe
```

The `app` folder can also be opened directly in Visual Studio, or in VS Code with
the CMake Tools extension.

## macOS

Install the Vulkan SDK (it includes MoltenVK), then use the same `cmake` commands
as Windows. The app has to enable the Vulkan portability enumeration extension
to find the GPU on macOS.
