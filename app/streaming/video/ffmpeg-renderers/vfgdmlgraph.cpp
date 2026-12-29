// SPDX-License-Identifier: GPL-3.0-only
// Native DirectML pure-FP16 graph builder for FGX_Medium
// (adapted from Likely7/Veyra-NRVideo, GPL-3.0, using Microsoft DirectMLX.h MIT).

#ifndef DML_TARGET_VERSION
#define DML_TARGET_VERSION 0x6300
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <DirectML.h>
#include <wrl/client.h>

#include "vfgdmlgraph.h"
#include <optional>
#include <DirectMLX.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <exception>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace kaneplay::vfg {
namespace {

constexpr DML_TENSOR_DATA_TYPE kFp16 = DML_TENSOR_DATA_TYPE_FLOAT16;

const FgxTensor& requireTensor(const std::unordered_map<std::string, FgxTensor>& weights,
                               const std::string& key,
                               std::initializer_list<int64_t> expectedDims = {})
{
    auto it = weights.find(key);
    if (it == weights.end()) {
        throw std::runtime_error("Missing VFG weight tensor: " + key);
    }
    if (expectedDims.size() > 0) {
        size_t expectedElems = 1;
        for (int64_t d : expectedDims) expectedElems *= size_t(d);
        if (it->second.dims.size() != expectedDims.size() ||
            !std::equal(it->second.dims.begin(), it->second.dims.end(), expectedDims.begin()) ||
            it->second.fp16.size() != expectedElems) {
            throw std::runtime_error("Unexpected VFG weight tensor shape: " + key);
        }
    }
    return it->second;
}

class NativeGraphBuilder {
public:
    NativeGraphBuilder(IDMLDevice* device,
                       const std::unordered_map<std::string, FgxTensor>& weights,
                       uint32_t dynamicInputCount)
        : graph(device), weights_(weights), dynamicCount_(dynamicInputCount), nextStaticIdx_(dynamicInputCount)
    {
        graph.SetTensorPolicy(dml::TensorPolicy::Default());
    }

    dml::Expression dynamicInput(uint32_t idx, dml::TensorDimensions dims, bool interleaved = false)
    {
        if (idx >= dynamicCount_) throw std::logic_error("dynamicInput index out of range");
        auto policy = interleaved ? dml::TensorPolicy::InterleavedChannel() : dml::TensorPolicy::Default();
        return dml::InputTensor(graph, idx, dml::TensorDesc(kFp16, DML_TENSOR_FLAG_NONE, std::move(dims), policy));
    }

    dml::Expression staticFp16(const std::vector<uint16_t>& data,
                               dml::TensorDimensions dims,
                               bool ownedByDml)
    {
        size_t elems = 1;
        for (uint32_t d : dims) elems *= size_t(d);
        if (data.size() != elems) {
            throw std::runtime_error("staticFp16 size mismatch");
        }
        const uint32_t idx = nextStaticIdx_++;
        DmlStaticInput s;
        s.inputIndex = idx;
        s.ownedByDml = ownedByDml;
        s.bytes.resize(data.size() * sizeof(uint16_t));
        std::memcpy(s.bytes.data(), data.data(), s.bytes.size());
        statics_.push_back(std::move(s));

        const DML_TENSOR_FLAGS flags = ownedByDml ? DML_TENSOR_FLAG_OWNED_BY_DML : DML_TENSOR_FLAG_NONE;
        return dml::InputTensor(graph, idx, dml::TensorDesc(kFp16, flags, std::move(dims), dml::TensorPolicy::Default()));
    }

    dml::Expression paramFp16(const std::string& key, dml::TensorDimensions dims, bool ownedByDml)
    {
        const auto& t = requireTensor(weights_, key);
        return staticFp16(t.fp16, std::move(dims), ownedByDml);
    }

    dml::Expression conv2d(dml::Expression x,
                           const std::string& weightKey,
                           const std::string& biasKey,
                           uint32_t stride,
                           uint32_t pad,
                           uint32_t dilation,
                           uint32_t groups = 1,
                           dml::FusedActivation act = dml::FusedActivation::None())
    {
        const auto& wt = requireTensor(weights_, weightKey);
        if (wt.dims.size() != 4) throw std::runtime_error("Conv weight not 4D: " + weightKey);
        const uint32_t coutC = uint32_t(wt.dims[0]);
        const uint32_t cinPerGrp = uint32_t(wt.dims[1]);
        const uint32_t kh = uint32_t(wt.dims[2]);
        const uint32_t kw = uint32_t(wt.dims[3]);

        auto filter = staticFp16(wt.fp16, { coutC, cinPerGrp, kh, kw }, true);
        dml::Optional<dml::Expression> bias = dml::NullOpt;
        if (!biasKey.empty()) {
            bias = paramFp16(biasKey, { 1, coutC, 1, 1 }, true);
        }
        const uint32_t st[]  = { stride, stride };
        const uint32_t dil[] = { dilation, dilation };
        const uint32_t pd[]  = { pad, pad };
        return dml::Convolution(x, filter, bias,
                                DML_CONVOLUTION_MODE_CROSS_CORRELATION,
                                DML_CONVOLUTION_DIRECTION_FORWARD,
                                st, dil, pd, pd, {}, groups, act);
    }

    dml::Expression prelu(dml::Expression x, const std::string& slopeKey)
    {
        const auto& outSizes = x.GetOutputDesc().sizes;
        const uint32_t coutC = outSizes[1];
        auto slope = paramFp16(slopeKey, { 1, coutC, 1, 1 }, false);
        auto slopeBcast = dml::Reinterpret(slope, outSizes, dml::TensorStrides{ 0, 1, 0, 0 });
        return dml::ActivationParameterizedRelu(x, slopeBcast);
    }

    dml::Expression convPrelu(dml::Expression x,
                              const std::string& weightKey,
                              const std::string& biasKey,
                              const std::string& slopeKey,
                              uint32_t stride)
    {
        return prelu(conv2d(x, weightKey, biasKey, stride, 1, 1, 1), slopeKey);
    }

    dml::Expression rmsNormLastAxis(dml::Expression x, const std::string& weightKey, float eps)
    {
        const auto& sizes = x.GetOutputDesc().sizes;
        const uint32_t C = sizes[3];
        auto scale = paramFp16(weightKey, { 1, 1, 1, C }, false);
        auto scaleBcast = dml::Reinterpret(scale, sizes, dml::TensorStrides{ 0, 0, 0, 1 });
        const uint32_t axes[] = { 3 };
        return dml::MeanVarianceNormalization(x, scaleBcast, dml::NullOpt, axes, true, false, eps);
    }

    dml::Expression gemm2D(dml::Expression x2d,
                           uint32_t M, uint32_t K, uint32_t N,
                           const std::vector<uint16_t>& wData,
                           bool transB,
                           const std::vector<uint16_t>* bData = nullptr)
    {
        const dml::TensorDimensions wDims = transB
            ? dml::TensorDimensions{ 1, 1, N, K }
            : dml::TensorDimensions{ 1, 1, K, N };
        auto wExpr = staticFp16(wData, wDims, true);
        dml::Optional<dml::Expression> cExpr = dml::NullOpt;
        if (bData) {
            auto bRaw = staticFp16(*bData, { 1, 1, 1, N }, false);
            cExpr = dml::Reinterpret(bRaw, { 1, 1, M, N }, dml::TensorStrides{ 0, 0, 0, 1 });
        }
        return dml::Gemm(x2d, wExpr, cExpr,
                         DML_MATRIX_TRANSFORM_NONE,
                         transB ? DML_MATRIX_TRANSFORM_TRANSPOSE : DML_MATRIX_TRANSFORM_NONE,
                         1.0f, 1.0f);
    }

    dml::Expression ps2Ps2ToNchw(dml::Expression xNhwc)
    {
        constexpr auto kCrd = DML_DEPTH_SPACE_ORDER_COLUMN_ROW_DEPTH;
        graph.SetTensorPolicy(dml::TensorPolicy::Default());
        auto y = dml::DepthToSpace(xNhwc, 2, kCrd);
        return dml::DepthToSpace(y, 2, kCrd);
    }

    DmlCompiledGraph compile(std::initializer_list<dml::Expression> outputs)
    {
        DmlCompiledGraph out;
        out.dynamicInputs = dynamicCount_;
        out.totalInputs = nextStaticIdx_;
        out.outputs = uint32_t(outputs.size());
        out.staticInputs = std::move(statics_);
        out.op = graph.Compile(DML_EXECUTION_FLAG_ALLOW_HALF_PRECISION_COMPUTATION,
                               dml::Span<const dml::Expression>(outputs.begin(), outputs.size()),
                               out.totalInputs);
        return out;
    }

    dml::Graph graph;

private:
    const std::unordered_map<std::string, FgxTensor>& weights_;
    uint32_t dynamicCount_ = 0;
    uint32_t nextStaticIdx_ = 0;
    std::vector<DmlStaticInput> statics_;
};

} // namespace

bool supportsNativeDmlFeatureLevel63(IDMLDevice* dmlDevice)
{
    if (!dmlDevice) return false;
    DML_FEATURE_LEVEL requested[] = { DML_FEATURE_LEVEL_6_3 };
    DML_FEATURE_QUERY_FEATURE_LEVELS query{ 1u, requested };
    DML_FEATURE_DATA_FEATURE_LEVELS data{};
    return SUCCEEDED(dmlDevice->CheckFeatureSupport(
               DML_FEATURE_FEATURE_LEVELS, sizeof(query), &query, sizeof(data), &data)) &&
           data.MaxSupportedFeatureLevel >= DML_FEATURE_LEVEL_6_3;
}

bool buildMediumNativeDml(IDMLDevice* dmlDevice,
                          const std::unordered_map<std::string, FgxTensor>& weights,
                          uint32_t padH, uint32_t padW,
                          MediumNativeDmlPlan& outPlan,
                          std::string& error)
{
    if (!dmlDevice || padH < 16u || padW < 16u || (padH % 16u) != 0u || (padW % 16u) != 0u) {
        error = "FGX_Medium native DML requires valid device and 16-aligned padH/padW";
        return false;
    }

    try {
        outPlan = {};
        const uint32_t H = padH, W = padW;
        const uint32_t h2 = H / 2u, w2 = W / 2u;
        const uint32_t h4 = H / 4u, w4 = W / 4u;
        const uint32_t h8 = H / 8u, w8 = W / 8u;
        const uint32_t h16 = H / 16u, w16 = W / 16u;
        const uint32_t n1 = h8 * w8;
        const uint32_t n2 = h16 * w16;

        const float rpbHostScale = 0.5f * std::sqrt(32.0f);
        for (uint32_t bi = 0; bi < 4u; ++bi) {
            auto scaleRpb = [&](const std::string& key, uint32_t numHeads, std::vector<uint16_t>& dst) {
                const auto& t = requireTensor(weights, key, { int64_t(numHeads), 64, 64 });
                dst.resize(t.fp16.size());
                for (size_t i = 0; i < dst.size(); ++i) {
                    dst[i] = f32ToF16(f16ToF32(t.fp16[i]) * rpbHostScale);
                }
            };
            scaleRpb("attn1." + std::to_string(bi) + ".attn.rel_pos_bias", 4u, outPlan.a1RpbScaled[bi]);
            scaleRpb("attn2." + std::to_string(bi) + ".attn.rel_pos_bias", 8u, outPlan.a2RpbScaled[bi]);
        }

        auto emitMedQkv = [&](NativeGraphBuilder& gb, dml::Expression x2d,
                              const std::string& bp, uint32_t N, uint32_t C) -> dml::Expression {
            gb.graph.SetTensorPolicy(dml::TensorPolicy::Default());
            const float eps = 0.0001220703125f / float(C);
            auto xn1 = gb.rmsNormLastAxis(x2d, bp + ".norm1.weight", eps);
            const auto& qkvW = requireTensor(weights, bp + ".attn.qkv.weight", { int64_t(3u * C), int64_t(C) });
            return gb.gemm2D(xn1, N, C, 3u * C, qkvW.fp16, true, nullptr);
        };

        // 1) Stem: L0..L7 + 7-branch conv_fused + conv_proj1 + attn1.0 (RMSNorm1 + QKV)
        {
            NativeGraphBuilder gb(dmlDevice, weights, 1u);
            auto img1x = gb.dynamicInput(0, { 1, 6, H, W }, false);
            gb.graph.SetTensorPolicy(dml::TensorPolicy::InterleavedChannel());

            auto f1 = gb.convPrelu(img1x, "conv1.weight", "conv1.bias", "conv1.prelu", 1u);
            f1      = gb.convPrelu(f1,    "conv2.weight", "conv2.bias", "conv2.prelu", 1u);

            auto f2 = gb.convPrelu(f1,    "conv3.weight", "conv3.bias", "conv3.prelu", 2u);
            f2      = gb.convPrelu(f2,    "conv4.weight", "conv4.bias", "conv4.prelu", 1u);
            f2      = gb.convPrelu(f2,    "conv5.weight", "conv5.bias", "conv5.prelu", 1u);

            auto f3 = gb.convPrelu(f2,    "conv6.weight", "conv6.bias", "conv6.prelu", 2u);
            f3      = gb.convPrelu(f3,    "conv7.weight", "conv7.bias", "conv7.prelu", 1u);
            f3      = gb.convPrelu(f3,    "conv8.weight", "conv8.bias", "conv8.prelu", 1u);

            struct BranchSpec { dml::Expression src; uint32_t idx; uint32_t stride; uint32_t dil; };
            const BranchSpec specs[7] = {
                { f3, 0, 2, 1 },
                { f2, 1, 4, 1 }, { f2, 2, 4, 2 },
                { f1, 3, 8, 1 }, { f1, 4, 8, 2 }, { f1, 5, 8, 3 }, { f1, 6, 8, 4 },
            };
            std::vector<dml::Expression> branches;
            branches.reserve(7);
            for (const auto& s : specs) {
                const std::string kp = "conv_fused.branch" + std::to_string(s.idx);
                branches.push_back(gb.conv2d(s.src, kp + ".weight", kp + ".bias", s.stride, s.dil, s.dil));
            }
            auto fused  = dml::Join(branches, 1);
            gb.graph.SetTensorPolicy(dml::TensorPolicy::InterleavedChannel());
            auto p1Nhwc = gb.conv2d(fused, "conv_proj1.weight", "conv_proj1.bias", 1u, 0u, 1u);
            auto x0Flat = dml::Reinterpret(p1Nhwc, { 1, 1, n1, 128 }, dml::NullOpt);
            auto qkv0   = emitMedQkv(gb, x0Flat, "attn1.0", n1, 128u);

            outPlan.stem = gb.compile({ p1Nhwc, qkv0 });
        }

        // 2) 8 Transformer blocks (each split into Part A + HLSL ExactGelu + Part B)
        for (uint32_t b = 0; b < 8u; ++b) {
            const bool isA2 = (b >= 4u);
            const uint32_t bi = b & 3u;
            const uint32_t C = isA2 ? 256u : 128u;
            const uint32_t N = isA2 ? n2 : n1;
            const float eps = 0.0001220703125f / float(C);
            const std::string bp = (isA2 ? "attn2." : "attn1.") + std::to_string(bi);

            {
                NativeGraphBuilder gb(dmlDevice, weights, 2u);
                auto xIn    = gb.dynamicInput(0, { 1, 1, N, C }, false);
                auto attnIn = gb.dynamicInput(1, { 1, 1, N, C }, false);

                const auto& prjW = requireTensor(weights, bp + ".attn.proj.weight", { int64_t(C), int64_t(C) });
                const auto& prjB = requireTensor(weights, bp + ".attn.proj.bias",   { int64_t(C) });
                const auto& fc1W = requireTensor(weights, bp + ".mlp.fc1.weight",   { int64_t(4u * C), int64_t(C) });
                const auto& fc1B = requireTensor(weights, bp + ".mlp.fc1.bias",     { int64_t(4u * C) });

                auto projOut = gb.gemm2D(attnIn, N, C, C, prjW.fp16, true, &prjB.fp16);
                auto x1      = dml::Add(xIn, projOut);
                auto xn2     = gb.rmsNormLastAxis(x1, bp + ".norm2.weight", eps);
                auto h1      = gb.gemm2D(xn2, N, C, 4u * C, fc1W.fp16, true, &fc1B.fp16);

                outPlan.blockA[b] = gb.compile({ x1, h1 });
            }

            {
                NativeGraphBuilder gb(dmlDevice, weights, 2u);
                auto x1In  = gb.dynamicInput(0, { 1, 1, N, C }, false);
                auto mlpIn = gb.dynamicInput(1, { 1, 1, N, 4u * C }, false);

                const auto& fc2W = requireTensor(weights, bp + ".mlp.fc2.weight", { int64_t(C), int64_t(4u * C) });
                const auto& fc2B = requireTensor(weights, bp + ".mlp.fc2.bias",   { int64_t(C) });

                auto mlpOut = gb.gemm2D(mlpIn, N, 4u * C, C, fc2W.fp16, true, &fc2B.fp16);
                auto xNext  = dml::Add(x1In, mlpOut);

                if (bi < 3u) {
                    const std::string nextBp = (isA2 ? "attn2." : "attn1.") + std::to_string(bi + 1u);
                    auto qkvNext = emitMedQkv(gb, xNext, nextBp, N, C);
                    outPlan.blockB[b] = gb.compile({ xNext, qkvNext });
                } else if (!isA2) {
                    auto a1Nhwc = dml::Reinterpret(xNext, { 1, 128, h8, w8 },
                                                   dml::TensorStrides{ h8 * w8 * 128u, 1u, w8 * 128u, 128u });
                    // DirectML 1.15.4 stride-2 Conv2D (128->256) hits a slow fallback on NHWC; materialize NCHW once
                    // and reuse for both DepthToSpace and conv_proj2.
                    gb.graph.SetTensorPolicy(dml::TensorPolicy::Default());
                    auto a1Nchw  = dml::Identity(a1Nhwc);
                    auto attn1Ps = gb.ps2Ps2ToNchw(a1Nchw);
                    auto p2Nchw  = gb.conv2d(a1Nchw, "conv_proj2.weight", "conv_proj2.bias", 2u, 1u, 1u);
                    gb.graph.SetTensorPolicy(dml::TensorPolicy::InterleavedChannel());
                    auto p2Nhwc  = dml::Identity(p2Nchw);
                    auto p2Flat  = dml::Reinterpret(p2Nhwc, { 1, 1, n2, 256 }, dml::NullOpt);
                    auto qkv20   = emitMedQkv(gb, p2Flat, "attn2.0", n2, 256u);

                    outPlan.blockB[b] = gb.compile({ attn1Ps, p2Nhwc, qkv20 });
                } else {
                    auto a2Nhwc = dml::Reinterpret(xNext, { 1, 256, h16, w16 },
                                                   dml::TensorStrides{ h16 * w16 * 256u, 1u, w16 * 256u, 256u });
                    auto attn2Ps = gb.ps2Ps2ToNchw(a2Nhwc);
                    outPlan.blockB[b] = gb.compile({ attn2Ps });
                }
            }
        }

        // 3) Stage 1 decoder
        {
            NativeGraphBuilder gb(dmlDevice, weights, 3u);
            auto attn2Ps = gb.dynamicInput(0, { 1, 16, h4, w4 }, false);
            auto img4x   = gb.dynamicInput(1, { 1, 6,  h4, w4 }, false);
            auto tIn     = gb.dynamicInput(2, { 1, 1,  1,  1  }, false);

            gb.graph.SetTensorPolicy(dml::TensorPolicy::InterleavedChannel());
            auto tMap = dml::Identity(dml::Reinterpret(tIn, { 1, 1, h4, w4 }, dml::TensorStrides{ 0, 0, 0, 0 }));
            const dml::Expression d1Parts[] = { attn2Ps, img4x, tMap };
            auto d1In = dml::Join(d1Parts, 1);

            auto y = gb.convPrelu(d1In, "stage1.conv_out1.weight", "stage1.conv_out1.bias", "stage1.conv_out1.prelu", 1u);
            y      = gb.convPrelu(y,    "stage1.conv_out2.weight", "stage1.conv_out2.bias", "stage1.conv_out2.prelu", 1u);
            gb.graph.SetTensorPolicy(dml::TensorPolicy::Default());
            auto s1Out = gb.conv2d(y, "stage1.conv_out3.weight", "stage1.conv_out3.bias", 1u, 1u, 1u);
            outPlan.stage1 = gb.compile({ s1Out });
        }

        // 4) Stage 2 decoder
        {
            NativeGraphBuilder gb(dmlDevice, weights, 4u);
            auto attn1Ps = gb.dynamicInput(0, { 1, 8,  h2, w2 }, false);
            auto img2x   = gb.dynamicInput(1, { 1, 6,  h2, w2 }, false);
            auto midWarp = gb.dynamicInput(2, { 1, 24, h2, w2 }, false);
            auto tIn     = gb.dynamicInput(3, { 1, 1,  1,  1  }, false);

            gb.graph.SetTensorPolicy(dml::TensorPolicy::InterleavedChannel());
            auto tMap = dml::Identity(dml::Reinterpret(tIn, { 1, 1, h2, w2 }, dml::TensorStrides{ 0, 0, 0, 0 }));
            const dml::Expression d2Parts[] = { attn1Ps, img2x, midWarp, tMap };
            auto d2In = dml::Join(d2Parts, 1);

            auto y = gb.convPrelu(d2In, "stage2.conv_out1_b.weight", "stage2.conv_out1_b.bias", "stage2.conv_out1_b.prelu", 1u);
            y      = gb.convPrelu(y,    "stage2.conv_out2.weight",   "stage2.conv_out2.bias",   "stage2.conv_out2.prelu",   1u);
            gb.graph.SetTensorPolicy(dml::TensorPolicy::Default());
            auto s2Out = gb.conv2d(y, "stage2.conv_out3.weight", "stage2.conv_out3.bias", 1u, 1u, 1u);
            outPlan.stage2 = gb.compile({ s2Out });
        }

        return true;
    } catch (const std::exception& ex) {
        error = std::string("buildMediumNativeDml failed: ") + ex.what();
        return false;
    }
}

} // namespace kaneplay::vfg
