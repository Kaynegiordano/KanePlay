// SPDX-License-Identifier: GPL-3.0-only
// Native DirectML (IDMLCompiledOperator / DirectMLX) pure-FP16 graph builder
// for FGX_Medium (adapted from Likely7/Veyra-NRVideo, GPL-3.0).
#pragma once

#include "vfgweights.h"

#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

struct IDMLDevice;
struct IDMLCompiledOperator;

namespace kaneplay::vfg {

struct DmlStaticInput {
    uint32_t inputIndex = 0;
    bool ownedByDml = false;
    std::vector<uint8_t> bytes;
};

struct DmlCompiledGraph {
    Microsoft::WRL::ComPtr<IDMLCompiledOperator> op;
    uint32_t totalInputs = 0;
    uint32_t dynamicInputs = 0;
    uint32_t outputs = 0;
    std::vector<DmlStaticInput> staticInputs;
};

struct MediumNativeDmlPlan {
    DmlCompiledGraph stem;                     // img_1x -> (a1_x0, a1_qkv)
    std::array<DmlCompiledGraph, 8> blockA;    // (x_in, attn_in) -> (x1_out, mlp_out)
    std::array<DmlCompiledGraph, 8> blockB;    // (x1_in, mlp_in) -> next (x_out, qkv_out) / ps outputs
    DmlCompiledGraph stage1;                   // (attn2_ps, img_4x, t) -> stage1_out
    DmlCompiledGraph stage2;                   // (attn1_ps, img_2x, mid_warp, t) -> stage2_out
    std::array<std::vector<uint16_t>, 4> a1RpbScaled;
    std::array<std::vector<uint16_t>, 4> a2RpbScaled;
};

bool supportsNativeDmlFeatureLevel63(IDMLDevice* dmlDevice);

bool buildMediumNativeDml(IDMLDevice* dmlDevice,
                          const std::unordered_map<std::string, FgxTensor>& weights,
                          uint32_t padH, uint32_t padW,
                          MediumNativeDmlPlan& outPlan,
                          std::string& error);

} // namespace kaneplay::vfg
