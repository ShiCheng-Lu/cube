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
    libdrm-dev libcamera-dev
```

`libdrm-dev` and `libcamera-dev` are optional: without libdrm the app builds with
only the window mode, without libcamera it builds without the camera.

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

The menu writes with a font from `res/` if there is one: `font.ttf` (or
`font.otf`), else the first `.ttf`/`.otf` there, e.g.
[JetBrains Mono](https://www.jetbrains.com/lp/mono/) or
[Atkinson Hyperlegible](https://www.brailleinstitute.org/freefont/) (both
under the SIL Open Font License, which lets it ship with the app). Without
one it uses its built-in line font. The program prints which font it loaded.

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

- By default HDMI-A-1 shows LEFT (+x) and HDMI-A-2 shows RIGHT (-z), turned
  270 degrees (90 clockwise); DSI-2 (the top panel) is turned 180 degrees. Other
  square screens get the faces left over (TOP, +y) and any
  other screen (a monitor) shows the overview. Change the defaults in
  `kDefaultFaces` / `kDefaultRotations` in `src/main.cpp`. The start-up output
  lists which screen shows what.
- `--identify` shows each screen's face and connector name instead of the scene,
  with an arrow to the corner the three panels share: mount each panel so all
  three arrows meet there. Fix the order with the connector names it shows:
  `./cube --identify --top DSI-1 --left HDMI-A-2 --right HDMI-A-1`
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
  - WI-FI lists the networks around,
    strongest first, three at a time. Tap one to join it: a secured one asks
    for its password on an on-screen keyboard (?123 for digits and
    punctuation, SHIFT for one capital). OTHER NETWORK is for one that
    doesn't announce its name. With the camera built in, SCAN QR CODE joins
    from a Wi-Fi QR code instead (the kind phones show to share a network,
    `WIFI:T:WPA;S:<name>;P:<password>;;`): hold it in front of the cube's
    corner, where the camera is, and it joins as soon as the code is read.
    The page shows what the camera sees, mirrored like a looking glass, with
    a green outline around any code it spots, to line the code up.
    The camera reads codes only while that page is open; with eye tracking
    running it shares the tracker's frames, otherwise it's opened just for
    that page. Codes are read by quirc, which CMake downloads. The network is saved, and the Pi rejoins it
    by itself after a reboot. This goes through NetworkManager (`nmcli`),
    which Raspberry Pi OS Bookworm uses, and needs two things set up once:
    - The Wi-Fi country, or the radio stays off: `sudo raspi-config nonint
      do_wifi_country US` (your country's code).
    - Permission to change networks, which polkit (like SHUT DOWN below)
      refuses an app running over SSH or as a service: `sh install-polkit.sh`
      (see [Permissions](#permissions)).
    Without it the networks are still listed, but joining fails with "Not
    allowed: needs the polkit rule". `nmcli device wifi list` and
    `journalctl -u cube` help when something doesn't work.
  - SCREENS (on the cube's screens, not in the window) fixes the wiring
    while it runs: SWAP LEFT AND RIGHT for HDMI cables plugged in the other
    way round, and TURN LEFT/RIGHT/TOP to turn a panel's picture 90 degrees
    counter-clockwise (the number is its turn now). While the page is open
    each side panel shows its face's name and an arrow, which should point
    to the corner the three panels share. Swapping keeps each panel's turn
    with it. Changes last until the app stops: each one prints the options
    that give the same result (`screens: --left ... --rotate ...`, also in
    `journalctl -u cube`), for the command line or as new defaults
    (`kDefaultFaces`, `kDefaultRotations` in `src/main.cpp`).
  - SHUT DOWN (tap it twice) quits and powers the Pi off with `systemctl
    poweroff`. That works for the user logged in on the Pi's own console.
    Over SSH or as a service, polkit refuses it unless a rule allows it.
    `sh install-polkit.sh` allows it (see [Permissions](#permissions)).
    Check with `systemctl poweroff` over SSH: it should power off without
    asking for a password.
- Nothing else may be driving the screens: stop the desktop first if one is
  running (`sudo systemctl stop lightdm`). The console comes back on exit (Ctrl+C).
- `--camera-preview` shows the camera (e.g. on CSI-0) on every screen instead of
  the model, to check it works; no model file needed:
  `./cube --camera-preview`. The start-up output lists the cameras libcamera
  found (`--camera <index>` picks another one) and the frame size it chose, then
  the frame rate every 5 s. Each screen shows the middle of the picture, turned
  like that screen's other pictures. If no camera is listed, check
  `rpicam-hello --list-cameras` first. Nothing else may be using the camera.
- Face detection: built in when libcamera is found (or with
  `-DCUBE_FACE_DETECTION=ON`; `OFF` to leave it out). CMake downloads
  TensorFlow Lite and MediaPipe's BlazeFace model (FaceDetector, short range);
  the model goes to `models/` next to the executable. TensorFlow Lite is built
  from source the first time, which takes a while (expect 20-40 min on a Pi 5).
  `--camera-preview` then marks the face found: box green, the person's right
  eye red, left eye blue, and prints every 5 s how often a face was found, the
  detection time, and where the eye is in the cube's space.
- Eye tracking: with face detection built in, the app follows the viewer's
  eyes with the camera, so each panel shows the cube from where they stand;
  while nobody is seen it keeps the last eye position (`--no-track` turns it
  off; so does EYE TRACKING in the menu, until it's tapped again). The camera is taken to sit at the corner the three panels share,
  looking out along the cube's diagonal with the top of its picture toward the
  TOP panel, behind a 160 degree fisheye lens; distance comes from the angle
  between the eyes (63 mm apart on average). To calibrate, run
  `--camera-preview` and compare the printed eye position with a tape measure:
  `--camera-roll <degrees>` if the camera is turned, `--camera-fov <degrees>`
  if distances are off (bigger FOV: nearer).
- The camera runs at 1296 x 972, the OV5647's (Zero Spy Camera's) full view
  at 30+ fps; frame times are capped at 33 ms, so in dim light it turns up the
  gain rather than dropping below 30 fps. Its full resolution (2592 x 1944)
  manages only 15 fps, a limit of the sensor itself. Range comes instead from
  searching the picture in smaller and smaller squares (spread over several
  frames while nobody is followed): in tests faces down to about 24 px wide
  were found, about 3.5 m from the 160 degree lens; distance gets noisier
  toward that (the eyes are only ~10 px apart), the direction much less so.
- Searching (nobody followed) runs 4 detectors side by side at low priority,
  so the renderer always comes first: flat out for 10 s after starting and 5 s
  after losing someone, otherwise only when the picture has changed since the
  last full search found nothing, and then at most every half second. An empty,
  still room costs next to nothing; following one face is one small detection
  a frame. `--camera-preview` prints how its frames split between following,
  searching and idle.
- Each screen line in the output says whether the GPU writes into the screen's
  buffers directly, or the CPU copies each frame (slower, used if sharing the
  buffers with the GPU fails).

### Permissions

Joining Wi-Fi networks and SHUT DOWN go through polkit, which refuses them to
an app running as a service or over SSH. `install-polkit.sh` installs two
rules into `/etc/polkit-1/rules.d` that allow them for one user, the one the
app runs as. Run it once from `app/` (it asks for sudo):

```
sh install-polkit.sh            # for you
sh install-polkit.sh <user>     # for another user
```

They take effect at once, with no restart; run it again to change the user.
The rules are `polkit/50-cube-wifi.rules` (NetworkManager) and
`polkit/50-cube-poweroff.rules` (power off). Polkit before 0.106 (e.g.
Bullseye) doesn't read `.rules` files and the script says so.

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
- SHUT DOWN and joining Wi-Fi need [the polkit rules](#permissions): a service
  isn't a console login.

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
