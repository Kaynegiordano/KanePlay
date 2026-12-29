// SPDX-License-Identifier: GPL-3.0-only
// Read-only FGX_Medium FP16 weight loader and geometry helper for KanePlay VFG
// (adapted from Likely7/Veyra-NRVideo, GPL-3.0).
// Never modifies nvVFXVideoFrameGeneration.dll on disk or in memory; verifies
// the untouched weight blob's SHA-256 digest via Windows BCrypt before reading.
#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace kaneplay::vfg {

struct FgxTensor {
    std::vector<int64_t> dims;
    std::vector<uint16_t> fp16;
};

struct FgxFlowGeometry {
    uint32_t srcW = 0;
    uint32_t srcH = 0;
    uint32_t flowW = 0;
    uint32_t flowH = 0;
    uint32_t padW = 0;
    uint32_t padH = 0;
    uint32_t padL = 0;
    uint32_t padR = 0;
    uint32_t padT = 0;
    uint32_t padB = 0;
};

// Computes FGX_Medium flow and padded geometry (align4 flow, align16 padded).
// Supports any short-edge flowResolution in [240, 1080] (e.g. 360, 480, 540, 720).
FgxFlowGeometry computeMediumGeometry(uint32_t srcW, uint32_t srcH, uint32_t flowResolution);

// Returns %LOCALAPPDATA%\KaneMode\vfg (where the 1-click installer puts the weights).
std::wstring defaultWeightsDirectory();

// Searches standard KaneMode / KanePlay / Veyra directories for a valid
// nvVFXVideoFrameGeneration.dll (checking file presence and minimum size).
std::wstring findWeightsFile();

// Reads all 138 FGX_Medium FP16 tensors in read-only mode directly from an
// untouched nvVFXVideoFrameGeneration.dll after verifying its SHA-256 digest.
bool loadMediumWeights(const std::wstring& dllOrDirPath,
                       std::unordered_map<std::string, FgxTensor>& outWeights,
                       std::string& error);

// IEEE-754 float32 <-> float16 helpers
uint16_t f32ToF16(float value);
float f16ToF32(uint16_t h);

} // namespace kaneplay::vfg
