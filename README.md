# Moonlight Cunny

Play visual novels on a 4K display while your host renders and streams at 1080p. Moonlight Cunny is a [Moonlight Qt](https://github.com/moonlight-stream/moonlight-qt) fork for Linux and Wayland. It runs [CuNNy](https://github.com/funnyplanter/CuNNy) on the client GPU to upscale each decoded frame before it reaches the display.

At 1920×1080, a single 2× pass fills a 3840×2160 screen. You can compare two models on the same scene, adjust how the client interprets color, and optionally use [lsfg-vk](https://github.com/PancakeTAS/lsfg-vk) to smooth scrolling text and camera pans.

## Build the client

Use a Wayland session with a Vulkan-capable GPU. Follow the [Moonlight Qt Linux build guide](https://github.com/moonlight-stream/moonlight-qt/wiki/Building-from-Source) for dependencies. Include Qt 6 with Wayland support, FFmpeg, Vulkan and libplacebo development files. The shader path requires the Vulkan renderer.

~~~sh
git clone --recurse-submodules https://github.com/carrotciallo/moonlight-cunny.git
cd moonlight-cunny
mkdir -p build
(cd build && qmake6 ../moonlight-qt.pro && make -j8)
MOONLIGHT_LSFG=0 ./cunny/moonlight-cunny
~~~

The [launcher](cunny/moonlight-cunny) selects Wayland, requests Vulkan and locates the [bundled shaders](cunny/shaders). The first launch above disables frame generation so you can evaluate upscaling on its own. If you built elsewhere, set `MOONLIGHT_BIN` to the absolute path of your executable.

## Compare the models

1. Pair with [Sunshine](https://github.com/LizardByte/Sunshine) and select **1080p, 60 FPS, SDR**. Start with automatic color range and forced PQ off.
2. Open a scene with small dialogue text, fine outlines and a flat background. Try **CuNNy 4x32** first, then **8x32**. Check the same edges in both and watch for dropped frames during motion. The larger model requires more GPU time.
3. Look for `CuNNy pipeline active` in the client log. To compare against the unfiltered stream, close the client and run:

~~~sh
MOONLIGHT_CUNNY=0 MOONLIGHT_LSFG=0 ./cunny/moonlight-cunny
~~~

To switch models without opening the settings, set `MOONLIGHT_CUNNY_MODEL` to `0` (off), `1` (4x32) or `2` (8x32).

## Sharpen the result

The **sharpening** slider in the client settings runs from 0 to 100% and is off by default. It applies [one small shader](cunny/shaders/sharpen.glsl) after upscaling, for SDR streams only. Start around 30–50%; near 100%, diagonal strokes begin to look jagged. Restart the client after changing it, or override it for one launch:

~~~sh
MOONLIGHT_CUNNY_SHARPEN=50 ./cunny/moonlight-cunny
~~~

If the whole picture looks soft, check the output size first. The client log prints `Vulkan output: WIDTHxHEIGHT`, which should match the panel's native resolution in fullscreen.

## Add frame generation

Choose an engine, multiplier and model options under **frame generation** in the client settings, then restart the client. Both engines are Vulkan layers that you install separately. CuNNy scales the image; the layer adds intermediate frames. Neither changes the host’s rendering resolution or simulation rate.

Neither engine spaces its frames evenly on its own, and a variable refresh rate does not correct that. Motion is smoothest when the stream’s frame rate times the multiplier reaches the display’s refresh rate, such as 60 FPS at 3× on a 165 Hz display; the excess frames are dropped. A higher flow scale tracks motion in more detail and uses more GPU time.

**[MAKO FG](https://github.com/eugeniosegala/MAKO)** does not need Lossless Scaling. Its layer source is public, but the model program ships as a binary and its weights carry a non-commercial license. Extract the MAKO Renderer Linux archive to `~/.local/opt/mako`, use its own installer, or point `MOONLIGHT_MAKO_DIR` at the extracted directory.

- MAKO can also run the LSFG 3.1 model of an installed Lossless Scaling. It falls back to its own model if that fails to load.
- Visual novels tolerate latency well. Streaming at 30 FPS leaves twice the GPU time per frame for CuNNy 8x32, and 5× yields 150 FPS on a 165 Hz display.
- Fine lines on fast-moving sprites can tear, and characters that appear one by one can flicker briefly. Setting the game’s text speed to instant avoids the latter.

**[lsfg-vk](https://github.com/PancakeTAS/lsfg-vk)** requires Lossless Scaling on its `lsfg-vk` Steam beta branch. The client passes its own settings, so lsfg-vk profiles are not used; only the `dll` path is read from `~/.config/lsfg-vk/conf.toml`.

If the selected engine is not installed, the client logs a warning and streams without it. To override the settings for one launch, set `MOONLIGHT_FRAMEGEN` to `off`, `lsfg` or `mako`. `MAKO_*` and `LSFGVK_*` variables also take precedence over the settings:

~~~sh
MOONLIGHT_FRAMEGEN=mako MAKO_MULTIPLIER=4 ./cunny/moonlight-cunny
~~~

## Check color and brightness

For SDR, leave forced PQ off unless you specifically need the client to produce PQ output. When using explicit PQ on Hyprland, the launcher can read the focused display’s SDR white level through `hyprctl` and Python 3. Focus the target display before launching.

If the picture looks washed out, dark or tinted, capture a frame before changing the range or saturation:

~~~sh
MOONLIGHT_COLOR_CAPTURE=120 ./cunny/moonlight-cunny
~~~

Open the latest `~/.cache/moonlight-cunny/capture-*` directory. Compare **decoded.ppm** with the host image first, then compare **processed.ppm** with **decoded.ppm**. A tint already present in the decoded image points to an earlier stage than the shader pass. The files contain screen contents; review them before sharing.

Moonlight’s own **Enable YUV 4:4:4** option requires support from both the host encoder and the client decoder; see the next section for an alternative. This fork does not independently negotiate 10-bit SDR. The desktop’s output bit depth alone cannot tell you the stream’s bit depth.

## Stream 4:4:4 without a 4:4:4 encoder

The **4:4:4 side channel** option captures the host’s desktop a second time and packs the full chroma into one double-height AV1 stream, sent over SSH. Capture, conversion, decoding and reconstruction all stay on the GPU, so its latency is close to that of the normal stream. Sunshine still carries audio, input and fallback video. It is limited to 1080p SDR and shows the whole desktop rather than one application. The host needs Linux with KMS and a VAAPI AV1 encoder; the client needs VAAPI AV1 decoding on the GPU that renders.

1. On the host, build the capture tool and give it the two capabilities it needs. Repeat the last command after every rebuild. File capabilities do not work on file systems mounted with `nosuid`.

   ~~~sh
   mkdir -p ~/.local/lib/moonlight-cunny
   cc -O2 -std=c11 cunny/capture444.c -o ~/.local/lib/moonlight-cunny/capture444 \
       $(pkg-config --cflags --libs libdrm gbm egl glesv2 libavformat libavcodec libavutil)
   sudo setcap cap_sys_admin,cap_sys_nice+ep ~/.local/lib/moonlight-cunny/capture444
   ~~~

2. Set up key-based SSH access from the client, enable the option and enter the computer’s name as Moonlight shows it, plus its SSH host or alias. To try it once without changing the settings, run `cunny/moonlight-cunny-444 SSH_HOST COMPUTER`.

Other computers are unaffected. If the side channel fails or stops, the client shows Sunshine’s video.

## Measure a change

[cunny/bench.py](cunny/bench.py) records JSON baselines and compares them. Run it on an otherwise idle machine:

~~~sh
cunny/bench.py render -o before.json                      # GPU time per model and sharpening setting
cunny/bench.py session SSH_HOST COMPUTER -o session.json  # real streams, fullscreen
cunny/bench.py compare before.json after.json
~~~

`session` needs the launcher in `~/.local/lib/moonlight-cunny` and the capture tool on the host. Neither mode measures input-to-photon latency or audio/video skew.

## Desktop shortcut

Run these commands from the repository root. Keep the checkout in place and make sure your desktop session includes `~/.local/bin` in `PATH`.

~~~sh
mkdir -p ~/.local/bin ~/.local/share/applications
ln -s "$PWD/cunny/moonlight-cunny" ~/.local/bin/moonlight-cunny
install -m644 cunny/moonlight-cunny.desktop ~/.local/share/applications/
~~~

## Credits and licensing

Moonlight Cunny builds on [Moonlight Qt](https://github.com/moonlight-stream/moonlight-qt) and retains its upstream license. The bundled CuNNy shaders are by [funnyplanter](https://github.com/funnyplanter/CuNNy) and licensed under [LGPL-3.0-or-later](cunny/shaders/LICENSE.CuNNy). Sunshine and lsfg-vk are separate projects.
