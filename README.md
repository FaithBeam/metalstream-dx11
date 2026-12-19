# MetalStream DX11

A stand-in for NVIDIA Streamline's `sl.interposer.dll` that lets Direct3D 11 games use DLSS on macOS
through D3DMetal's MetalFX upscaler.

Streamline refuses DLSS under D3DMetal because there is no NVIDIA driver. D3DMetal ships its own
`nvngx.dll`, which implements the NGX D3D11 API on top of MetalFX. This DLL exports the Streamline
functions a D3D11 game calls and drives that `nvngx.dll` directly, using the same parameter mapping as
Streamline's `sl.dlss` plugin (2.11.1). Reflex and PCL report as unavailable; their calls succeed and
do nothing.

Written for the neXt-Ray engine's DX11 exe (STALKER Anomaly / GAMMA). Its DX12 exe doesn't use Streamline.

## Requirements

- A Wine wrapper with D3DMetal (tested: Sikarugir, Wine 9, GPTK 4.0 beta 2).
- D3DMetal's `nvngx.dll` and `nvapi64.dll` copied into the prefix's `windows/system32`
  (from D3DMetal's `wine/x86_64-windows` folder). No vendor ID spoofing is needed.

## Build

```sh
./build.sh            # needs x86_64-w64-mingw32-g++
```

## Install

Copy `build/sl.interposer.dll` over the game's `bin/sl.interposer.dll` (back up the original first).
The exe imports it at load time, so a Mod Organizer 2 mod can't override it under Wine.

The DLL logs to `appdata/logs/metalstream_dx11.log` next to the game's `bin` folder.

## Tests

Run under the wrapper's Wine:

- `build/ngx_d3d11_probe.exe`: drives D3DMetal's NGX D3D11 API directly and checks an upscaled image.
- `build/engine_sim.exe [path\to\sl.interposer.dll]`: replays the neXt-Ray engine's Streamline calls
  against this DLL, checks the upscaled output and that the game's D3D11 state survives the evaluation.

## Third-party code

- `third_party/streamline`: NVIDIA Streamline 2.11.1 public headers (MIT), as shipped in the neXt-Ray
  engine source.
- `third_party/nvngx`: NGX headers from MetalStream with the `NVSDK_NGX_Parameter` vtable reordered for
  MinGW (see `LICENSE.MetalStream`).

## License

MIT (see `LICENSE`). The third-party headers keep their own licenses, listed above.
