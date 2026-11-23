For the title movie, keep the same graphics keys and add `--ndve-title`. Have `spirv-dis.exe` and `spirv-as.exe` beside `spirv-val.exe` and `spirv-opt.exe`:

```powershell
uv run --no-project --python 3.13 --with zstandard==0.25.0 python dm/windows/tools/win_nvn_shaders.py `
  --romfs "$env:DM_ROMFS" --xlate "$w\shader-xlate\dmsh_xlate.exe" --ndve-title --out "$w\vk-shaders-title" @keys
$env:DM_VK_SHADERS = "$w\vk-shaders-title"
```

This selects 159 modules: the 148 graphics modules plus the 11 distinct compute shaders from the 14 original dispatches of the first Rouleau model. The builder gets the keys from [`nvn_ndve.inc`](../dm/gfx/nvn/nvn_ndve.inc) and verifies their archive through the v131072 shader map. It keeps the actual color conversion, convolutions and resampler. The Windows-only SPIR-V pass rounds the HMMA accumulator after eight products, routes the known tensor addresses through the dispatch's ordinary storage buffers, and types the three surface writes as RGBA8, RGB10A2 and RGBA8. It does not change the Metal path.

Keep `compute.vkc` with `graphics.vkc` in the title library. Replay needs a 32-lane compute subgroup, and the `.vkr` metadata records each module's translated local size and workgroup memory, including HMMA scratch. `spirv-val` checks each module against Vulkan 1.3; the boot and frame capture still test the game's bindings, pipeline states and output.
