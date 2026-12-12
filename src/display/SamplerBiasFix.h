// SPDX-License-Identifier: MIT
#pragma once

namespace ru::display {

// Fixes the vanilla DX11 sampler rebuild bug in DxShaderContext::bindSamplersAndStaticTextures
// (0x1405FEA80, loop .pdata 0x1405FEB73..0x1405FEDCE):
// - Whenever a dispatch pass supplies a non-zero per-view MipLODBias ([rbx + 0x9F8] + 0x38 != 0,
//   such as TerrainTextureTree::renderTileLayersToRTs passing TextureGenerationMipBias = -1.0f),
//   the slow rebuild path (0x1405FEC15..0x1405FECC7) copies the raw baked anisotropy tier enum
//   [rdi + 0x18] (0..4) directly into D3D11_SAMPLER_DESC::MaxAnisotropy ([rbp - 0x44]) without
//   translating through ShaderSystemSettings or clamping to [1, 16], and overwrites MipLODBias
//   ([rbp - 0x48]) with the per-view bias alone, dropping ShaderSystemSettings::MipmapBias (+0x34).
// - Mid-hooking the post-clamp merge point at 0x1405FECA9 (immediately before sampler cache lookup
//   sub_1405EF890) applies the exact ShaderSystemSettings tier translation and MipmapBias sum.
void InstallSamplerBiasFix();

// Unhooks cleanly on DLL unload (never invoked during process exit).
void ShutdownSamplerBiasFix();

} // namespace ru::display
