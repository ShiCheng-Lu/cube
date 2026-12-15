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
cd outputs/release && ./cube
```

Clean with `rm -rf outputs`.

Test with test fbx, this came from ufbx sample data.
```
app/outputs/debug/cube test.fbx
```

## Headless Raspberry Pi (no desktop)

Without a desktop (`DISPLAY` and `WAYLAND_DISPLAY` unset, e.g. over SSH) the app
draws straight onto every connected screen through KMS: HDMI and the MIPI panel.
`--kms` / `--window` force one mode or the other.

```
sudo usermod -aG video,render,input $USER    # once, then log in again
cd outputs/release && ./cube ../../test.fbx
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
  `./cube --identify --top DSI-1 --left HDMI-A-1 --right HDMI-A-2 ../../test.fbx`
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
  off). The camera is taken to sit at the corner the three panels share,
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
