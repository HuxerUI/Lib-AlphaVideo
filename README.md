# Lib-AlphaVideo

Cross-platform GPU-composited transparent-channel video playback library for [HuxerUI](https://github.com/HuxerUI/HuxerUI), built on [Lib-Media](https://github.com/HuxerUI/Lib-Media). Decodes split RGB+Alpha MP4 assets through each platform's native media stack and composites premultiplied-alpha `ExternalTexture` frames across Windows, macOS, iOS, Android, Linux, and Web.

## Showcase

### Transparent playback

![The crystal astrolabe spins over checkerboard, light and dark backgrounds. A button beneath the video counts clicks before and after the switch to Heartbeats.](docs/showcase/transparent-playback.webp)

Switch backgrounds in the [player](examples/preview) to see the glow around the crystal and the translucent hearts.
With **Pass-Through** enabled, clicks reach the button beneath the video. Watch **Underlay Hits** increase.

### From frames to an AlphaPlayer package

![The packer scrubs through crystal animation frames, selects AlphaPlayer at 24 fps, exports the package and plays it against two backgrounds.](docs/showcase/sequence-to-alphaplayer.webp)

Choose **Demo** in the [packer](examples/packer) to generate 60 frames, then drag the slider to inspect them.
Select **AlphaPlayer** and **24** fps. **Export & Preview** writes `effect.mp4` and `config.json`, then plays the 2.5-second animation.

## Installation

### CMake

Add **one** of the following after `huxerui_add_app` (`HuxerUI::Media` is linked transitively):

```cmake
# By tag
huxerui_use_library(my_app
    TARGET HuxerUI::AlphaVideo
    URL "https://github.com/HuxerUI/Lib-AlphaVideo.git"
    TAG "${LIB_ALPHAVIDEO_TAG}"
)
```

```cmake
# By commit
huxerui_use_library(my_app
    TARGET HuxerUI::AlphaVideo
    URL "https://github.com/HuxerUI/Lib-AlphaVideo.git"
    COMMIT "${LIB_ALPHAVIDEO_COMMIT}"
)
```

### mcpp

```toml
[dependencies]
huxerui.alphavideo = "0.1.0"
```

```cpp
import huxerui;
import huxerui.alphavideo;
```

## Quick start

Register `huxerui::media::Install` and `huxerui::alphavideo::Install` in `AppOptions::application_hooks`:

```cpp
#include <huxerui/alphavideo.h>
#include <huxerui/huxerui.h>
#include <huxerui/media_player.h>
#include <app_resources.h>

using namespace huxerui;
using namespace huxerui::alphavideo;

[[huxerui::composable]]
View GiftOverlay() {
  return AlphaVideo(
    AlphaVideoSource::FromResource(app::raw::gift_vap_mp4, AlphaPacking::Auto),
    AlphaVideoPlayback{.playing = true, .iterations = 0, .muted = true},
    AlphaVideoViewOptions{.hit_test = AlphaHitTestMode::PassThrough}
  ).On<AlphaVideoEvents::Completed>([] {});
}

View App() {
  return Stack {
    MainContent(),
    GiftOverlay(),
  }.With(Align(HorizontalAlignment::Stretch, VerticalAlignment::Stretch));
}

const Application application{
    App,
    {
        .application_hooks = {
            huxerui::media::Install,
            huxerui::alphavideo::Install,
        },
    },
};
```

For imperative control or prioritized sequential effects, use `UseAlphaVideoController()` + `AlphaVideoView()` or `UseAlphaVideoQueue()` + `AlphaVideoQueueView()`.

## API

Public declarations live in [include/huxerui/alphavideo.h](include/huxerui/alphavideo.h) (`namespace huxerui::alphavideo`):

| Area | Entry points |
| --- | --- |
| Sources | `AlphaVideoSource` (`FromFile`, `FromFileReference`, `FromResource`, `FromAsset`, `FromHttp`, `FromAlphaPlayerPackage`), `AlphaPacking`, `AlphaRegionLayout` |
| Declarative | `AlphaVideo()`, `AlphaVideoPlayback`, `AlphaVideoViewOptions`, `AlphaVideoEvents` |
| Controller | `AlphaVideoController`, `UseAlphaVideoController()`, `AlphaVideoView()`, `AlphaVideoStatus`, `AlphaVideoMetadata`, `AlphaVideoError` |
| Effect queue | `AlphaVideoQueue`, `UseAlphaVideoQueue()`, `AlphaVideoQueueView()`, `AlphaVideoQueueItem`, `QueueOverflowPolicy` |

- Compositing is push-driven via `ExternalTexture::SubscribeFrameAvailable()` (works offscreen and while paused/seeking without per-frame recomposition).
- `AlphaHitTestMode::PassThrough` (default) lets pointer events pass through to underlying UI.
- Automatically pauses in background windows (`pause_in_background`) and respects `reduced_motion` (`honor_reduced_motion`).

## Formats

- **Split MP4:** `AlphaLeftRgbRight`, `RgbLeftAlphaRight`, `AlphaTopRgbBottom`, `RgbTopAlphaBottom`, or custom `AlphaRegionLayout`.
- **Tencent VAP:** `AlphaPacking::Auto` scans the ISO-BMFF `vapc` box (full-res and half-res alpha; `isVapx` dynamic fusion layers are detected but not rendered).
- **ByteDance AlphaPlayer v2:** `FromAlphaPlayerPackage()` parses `config.json` (`portrait` / `landscape`, `rgbFrame` / `aFrame`, `align`).

## Platform backends

| Platform | GPU compositor | Output texture |
| --- | --- | --- |
| Windows | Direct3D 11 HLSL | `windows::D3D11Texture` |
| macOS | Metal (`CVMetalTextureCache`) | `macos::MetalTexture` |
| iOS | Metal (`CVMetalTextureCache`) | `ios::MetalTexture` |
| Android | EGL + OpenGL ES 3.0 | `android::GlTexture` |
| Linux | GTK 4 `GskGLShader` (CPU fallback) | `linux::GdkTexture` |
| Web | WebGL + WebCodecs `VideoFrame` | `web::VideoFrameTexture` |

## Examples

- [examples/preview](examples/preview) — Transparent video player bundled with two ready-to-play showcase assets (3D Crystal Astrolabe VAP + Heartbeats AlphaPlayer gift), drag-and-drop, backdrop inspection (`Checker` / `Dark` / `Light` / `Matte`), click-through toggle, and live region telemetry.
- [examples/packer](examples/packer) — Sequence-to-AlphaVideo encoder (PNG/JPEG sequence or procedural 3D demo → H.264 Split MP4 / Tencent VAP / AlphaPlayer package, zero external tools) with live preview.

```sh
cd examples/preview # or examples/packer
huxerui run windows --profile release
```

## Tests

```sh
cmake -S . -B build/tests -G Ninja -DHUXERUI_ALPHAVIDEO_BUILD_TESTS=ON -DHUXERUI_HOME="$HUXERUI_HOME"
cmake --build build/tests
ctest --test-dir build/tests --output-on-failure
```

## License

[MIT License](LICENSE). Third-party sample asset notices are in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
