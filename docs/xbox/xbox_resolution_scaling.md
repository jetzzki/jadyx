# Resolution scaling in the D3D12 renderer

Per-game option **Internal resolution** (Settings > Graphics of a game, Image section):
100% (default), 75% or 50%. Read when the game starts; `boot.cfg` `resolution=100|75|50`
overrides it for one boot. It sets Eden's `resolution_setup`, which `Settings::UpdateRescalingInfo`
turns into `resolution_info` when the renderer starts. At 100% `resolution_info.active` is false
and nothing below runs.

Only below 100%: every scaled target lives next to its guest-sized resource, and above 100% that
copy grows past the guest's own size inside the app's 5 GiB.

## How it works

The decisions are VideoCommon::TextureCache's, as in the Vulkan backend: which render targets
scale (`ImageCanRescale`, `scale_rating`), when they go back to the guest's size (a blacklisted
view, an incompatible copy), and the scaled regions of blits and copies.

D3D12 side:

| Where | What |
|---|---|
| `d3d12_image_rescale.cpp` | `Image::ScaleUp/ScaleDown`: a committed resource at the scaled size, swapped with `resource` (with its state and allocation), contents drawn across by `BlitImageHelper` (linear color, point integer, depth, depth + stencil). The copies derived from the old resource (slice array, volume, cube, reinterpreted, depth feedback) are released and made again on use. |
| `d3d12_texture_cache.cpp` | Only single-sampled, single-layer 2D targets with a direct format can scale (`info.rescaleable` off otherwise, so their framebuffer stays unscaled). |
| `d3d12_image_transfer.cpp` | Uploads and downloads go through `ScopedGuestSize`: the guest-sized resource for the copy, scaled again after it. GC readback of a scaled image takes the normal download. |
| `d3d12_framebuffer.cpp` | A scaled framebuffer's extent is scaled. |
| `d3d12_rasterizer_state.cpp` | Viewports times `up_factor`, scissors through `ScaleUp`, while `IsRescaling()`. |
| `d3d12_graphics_pipeline.cpp`, `d3d12_compute_pipeline.cpp` | The rescaling push constants of the SPIR-V backend: one bit per texture and image descriptor whose image is scaled, and the down factor for graphics. |
| `d3d12_rasterizer.cpp`, `d3d12_present_blit.cpp` | The presented image reports its scaled size (FSR sizes its passes from it) and the guest size for the crop. |

Shaders: `RescalingPass` runs when `resolution_info.active`, so the SPIR-V (and the DXIL cache
key, which hashes it) differs from 100%: the first run at another scale builds its shaders again.

## Gate on the Series (pending)

1. A game at 75%: `jadyx_diag.txt` says `graphics: internal resolution 75%`.
2. No `could not scale` / `no memory for the scaled copy` warnings in the log.
3. The image is not shifted, cut or stretched; the HUD sits where it does at 100%.
4. FPS and memory compared with 100%, same place in the game.
