// SPDX-License-Identifier: GPL-3.0-only
// Read-only FGX_Medium FP16 weight loader (adapted from Likely7/Veyra-NRVideo, GPL-3.0).
#include "vfgweights.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <vector>

namespace kaneplay::vfg {
namespace {

constexpr uint32_t kMediumBlobOffset = 0x04A608u;
constexpr uint32_t kMediumBlobEnd    = 0x94BAD8u;
constexpr uint32_t kMediumBlobSize   = kMediumBlobEnd - kMediumBlobOffset; // 9,442,512 bytes

// Verified SHA-256 of untouched nvVFXVideoFrameGeneration.dll bytes [0x04A608 .. 0x94BAD8].
constexpr std::array<uint8_t, 32> kExpectedMediumBlobSha256 = {
    0x96, 0xf5, 0xa4, 0x0d, 0x70, 0xab, 0x9f, 0xda,
    0xad, 0xca, 0x45, 0x11, 0xe1, 0xd8, 0x70, 0x7f,
    0x0a, 0xe3, 0xfc, 0xdb, 0x00, 0x66, 0xf7, 0x58,
    0x57, 0x97, 0xf8, 0x35, 0x5c, 0x90, 0x8b, 0x57,
};

bool computeSha256(const uint8_t* data, size_t size, std::array<uint8_t, 32>& outHash)
{
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    auto cleanup = [&]() {
        if (hash) BCryptDestroyHash(hash);
        if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    };
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) {
        cleanup();
        return false;
    }
    DWORD objLen = 0, cbData = 0;
    if (BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&objLen), sizeof(objLen), &cbData, 0) != 0) {
        cleanup();
        return false;
    }
    std::vector<uint8_t> hashObj(objLen);
    if (BCryptCreateHash(alg, &hash, hashObj.data(), objLen, nullptr, 0, 0) != 0) {
        cleanup();
        return false;
    }
    if (BCryptHashData(hash, const_cast<PUCHAR>(data), ULONG(size), 0) != 0) {
        cleanup();
        return false;
    }
    const bool ok = (BCryptFinishHash(hash, outHash.data(), ULONG(outHash.size()), 0) == 0);
    cleanup();
    return ok;
}

std::wstring getEnvVar(const wchar_t* name)
{
    wchar_t buf[32768];
    DWORD len = GetEnvironmentVariableW(name, buf, DWORD(sizeof(buf) / sizeof(buf[0])));
    if (len == 0 || len >= DWORD(sizeof(buf) / sizeof(buf[0]))) {
        return {};
    }
    return std::wstring(buf, len);
}

std::wstring getExeDir()
{
    wchar_t buf[MAX_PATH];
    DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return {};
    }
    std::filesystem::path p(buf);
    return p.parent_path().wstring();
}

bool isValidCandidateFile(const std::filesystem::path& path)
{
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) {
        return false;
    }
    auto sz = std::filesystem::file_size(path, ec);
    return !ec && sz >= uintmax_t(kMediumBlobEnd);
}

struct TensorEntrySpec {
    const char* name;
    uint32_t fileOffset;
    uint32_t byteSize;
    std::array<int64_t, 4> dims;
    uint8_t rank;
};

} // namespace

uint16_t f32ToF16(float value)
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = (bits >> 16) & 0x8000u;
    const int32_t exp = int32_t((bits >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = bits & 0x007FFFFFu;
    if (exp <= 0) {
        if (exp < -10) return uint16_t(sign);
        mant = (mant | 0x00800000u) >> (1 - exp);
        if (mant & 0x00001000u) mant += 0x00002000u;
        return uint16_t(sign | (mant >> 13));
    }
    if (exp >= 31) return uint16_t(sign | 0x7C00u);
    if (mant & 0x00001000u) {
        mant += 0x00002000u;
        if (mant & 0x00800000u) {
            mant = 0;
            if (exp + 1 >= 31) return uint16_t(sign | 0x7C00u);
            return uint16_t(sign | uint32_t(exp + 1) << 10);
        }
    }
    return uint16_t(sign | (uint32_t(exp) << 10) | (mant >> 13));
}

float f16ToF32(uint16_t h)
{
    const uint32_t sign = uint32_t(h & 0x8000u) << 16;
    const uint32_t exp = (h >> 10) & 0x1Fu;
    const uint32_t mant = h & 0x03FFu;
    uint32_t bits = 0;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        } else {
            uint32_t m = mant;
            int32_t e = -14;
            while ((m & 0x0400u) == 0) { m <<= 1; --e; }
            m &= 0x03FFu;
            bits = sign | (uint32_t(e + 127) << 23) | (m << 13);
        }
    } else if (exp == 31) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

FgxFlowGeometry computeMediumGeometry(uint32_t srcW, uint32_t srcH, uint32_t flowResolution)
{
    FgxFlowGeometry g{};
    g.srcW = srcW;
    g.srcH = srcH;
    const uint32_t target = (flowResolution >= 240u && flowResolution <= 1080u)
        ? flowResolution : 540u;

    const uint32_t shortEdge = std::min(srcW, srcH);
    if (shortEdge > target) {
        const double scale = double(target) / double(shortEdge);
        const auto align4 = [](uint32_t v) { return (std::max(v, 32u) + 3u) & ~3u; };
        g.flowW = align4(uint32_t(std::lround(double(srcW) * scale)));
        g.flowH = align4(uint32_t(std::lround(double(srcH) * scale)));
    } else {
        g.flowW = std::max(srcW, 32u);
        g.flowH = std::max(srcH, 32u);
    }

    g.padW = (g.flowW + 15u) & ~15u;
    g.padH = (g.flowH + 15u) & ~15u;
    g.padL = (g.padW - g.flowW) >> 1u;
    g.padR = g.padW - g.flowW - g.padL;
    g.padT = (g.padH - g.flowH) >> 1u;
    g.padB = g.padH - g.flowH - g.padT;
    return g;
}

std::wstring defaultWeightsDirectory()
{
    std::wstring localAppData = getEnvVar(L"LOCALAPPDATA");
    if (!localAppData.empty()) {
        return (std::filesystem::path(localAppData) / L"KaneMode" / L"vfg").wstring();
    }
    std::wstring exeDir = getExeDir();
    if (!exeDir.empty()) {
        return (std::filesystem::path(exeDir) / L"vfg").wstring();
    }
    return L"vfg";
}

std::wstring findWeightsFile()
{
    namespace fs = std::filesystem;
    const wchar_t* kDllName = L"nvVFXVideoFrameGeneration.dll";
    std::vector<fs::path> candidates;

    // 1. Explicit environment override (directory or file path)
    std::wstring envDir = getEnvVar(L"KANEMODE_VFG_DIR");
    if (!envDir.empty()) {
        fs::path p(envDir);
        if (p.is_absolute()) {
            candidates.push_back(p);
            candidates.push_back(p / kDllName);
        }
    }

    // 2. KaneMode standard user data directory (%LOCALAPPDATA%\KaneMode\vfg)
    std::wstring localAppData = getEnvVar(L"LOCALAPPDATA");
    if (!localAppData.empty()) {
        fs::path lad(localAppData);
        candidates.push_back(lad / L"KaneMode" / L"vfg" / kDllName);
    }

    // 3. Alongside KanePlay.exe
    std::wstring exeDir = getExeDir();
    if (!exeDir.empty()) {
        fs::path ed(exeDir);
        candidates.push_back(ed / L"vfg" / kDllName);
        candidates.push_back(ed / L"runtime" / L"vfg-dml" / kDllName);
        candidates.push_back(ed / kDllName);
    }

    // 4. Existing Veyra installations (reuse user's existing copy if installed)
    if (!localAppData.empty()) {
        fs::path lad(localAppData);
        candidates.push_back(lad / L"Veyra" / L"components" / L"amd-vfg" / kDllName);
        candidates.push_back(lad / L"Veyra" / L"runtime" / L"vfg-dml" / kDllName);
        candidates.push_back(lad / L"Veyra" / L"runtime" / L"nvidia-vfg" / kDllName);
    }
    std::wstring progFiles = getEnvVar(L"ProgramFiles");
    if (!progFiles.empty()) {
        fs::path pf(progFiles);
        candidates.push_back(pf / L"Veyra" / L"runtime" / L"vfg-dml" / kDllName);
        candidates.push_back(pf / L"Veyra" / L"runtime" / L"nvidia-vfg" / kDllName);
        candidates.push_back(pf / L"Veyra" / L"runtime" / L"amd-vfg" / kDllName);
        candidates.push_back(pf / L"NVIDIA Corporation" / L"NVIDIA Video Effects" / L"bin" / kDllName);
    }

    for (const auto& c : candidates) {
        if (isValidCandidateFile(c)) {
            return c.lexically_normal().wstring();
        }
    }
    return {};
}

bool loadMediumWeights(const std::wstring& dllOrDirPath,
                       std::unordered_map<std::string, FgxTensor>& outWeights,
                       std::string& error)
{
    outWeights.clear();
    std::filesystem::path target(dllOrDirPath);
    std::error_code ec;
    if (std::filesystem::is_directory(target, ec)) {
        target /= L"nvVFXVideoFrameGeneration.dll";
    }
    if (!std::filesystem::is_regular_file(target, ec)) {
        error = "VFG Medium weight file not found";
        return false;
    }

    struct ModelMapping {
        HANDLE file = INVALID_HANDLE_VALUE;
        HANDLE mapping = nullptr;
        const uint8_t* bytes = nullptr;
        ~ModelMapping() {
            if (bytes) UnmapViewOfFile(bytes);
            if (mapping) CloseHandle(mapping);
            if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        }
    } model;

    model.file = CreateFileW(target.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (model.file == INVALID_HANDLE_VALUE) {
        error = "Cannot open VFG weight file (win32=" + std::to_string(GetLastError()) + ")";
        return false;
    }
    LARGE_INTEGER fileSize{};
    if (!GetFileSizeEx(model.file, &fileSize) || fileSize.QuadPart < int64_t(kMediumBlobEnd)) {
        error = "VFG weight file too small";
        return false;
    }
    model.mapping = CreateFileMappingW(model.file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (model.mapping) {
        model.bytes = static_cast<const uint8_t*>(MapViewOfFile(model.mapping, FILE_MAP_READ, 0, 0, 0));
    }
    if (!model.bytes) {
        error = "Failed to memory-map VFG weight file";
        return false;
    }

    std::array<uint8_t, 32> actualHash{};
    if (!computeSha256(model.bytes + kMediumBlobOffset, kMediumBlobSize, actualHash)) {
        error = "Failed to hash FGX_Medium weight blob";
        return false;
    }
    if (actualHash != kExpectedMediumBlobSha256) {
        error = "FGX_Medium weight blob SHA-256 mismatch (unsupported nvVFXVideoFrameGeneration.dll version)";
        return false;
    }

    const auto addTensor = [&](const std::string& name, uint32_t fileOff, uint32_t byteSize, std::initializer_list<int64_t> dims) {
        FgxTensor t;
        t.dims.assign(dims.begin(), dims.end());
        t.fp16.resize(byteSize / sizeof(uint16_t));
        std::memcpy(t.fp16.data(), model.bytes + fileOff, byteSize);
        outWeights.emplace(name, std::move(t));
    };

    static constexpr TensorEntrySpec kConvTensors[] = {
        { "conv1.weight", 0x04A620u, 1728u, {16, 6, 3, 3}, 4 },
        { "conv1.bias",   0x04ACE0u, 32u,   {16, 0, 0, 0}, 1 },
        { "conv1.prelu",  0x04AD00u, 32u,   {16, 0, 0, 0}, 1 },
        { "conv2.weight", 0x04AD20u, 4608u, {16, 16, 3, 3}, 4 },
        { "conv2.bias",   0x04BF20u, 32u,   {16, 0, 0, 0}, 1 },
        { "conv2.prelu",  0x04BF40u, 32u,   {16, 0, 0, 0}, 1 },
        { "conv3.weight", 0x04BF60u, 9216u, {32, 16, 3, 3}, 4 },
        { "conv3.bias",   0x04E360u, 64u,   {32, 0, 0, 0}, 1 },
        { "conv3.prelu",  0x04E3A0u, 64u,   {32, 0, 0, 0}, 1 },
        { "conv4.weight", 0x04E3E0u, 18432u,{32, 32, 3, 3}, 4 },
        { "conv4.bias",   0x052BE0u, 64u,   {32, 0, 0, 0}, 1 },
        { "conv4.prelu",  0x052C20u, 64u,   {32, 0, 0, 0}, 1 },
        { "conv5.weight", 0x052C60u, 18432u,{32, 32, 3, 3}, 4 },
        { "conv5.bias",   0x057460u, 64u,   {32, 0, 0, 0}, 1 },
        { "conv5.prelu",  0x0574A0u, 64u,   {32, 0, 0, 0}, 1 },
        { "conv6.weight", 0x0574E0u, 36864u,{64, 32, 3, 3}, 4 },
        { "conv6.bias",   0x0604E0u, 128u,  {64, 0, 0, 0}, 1 },
        { "conv6.prelu",  0x060560u, 128u,  {64, 0, 0, 0}, 1 },
        { "conv7.weight", 0x0605E0u, 73728u,{64, 64, 3, 3}, 4 },
        { "conv7.bias",   0x0725E0u, 128u,  {64, 0, 0, 0}, 1 },
        { "conv7.prelu",  0x072660u, 128u,  {64, 0, 0, 0}, 1 },
        { "conv8.weight", 0x0726E0u, 73728u,{64, 64, 3, 3}, 4 },
        { "conv8.bias",   0x0846E0u, 128u,  {64, 0, 0, 0}, 1 },
        { "conv8.prelu",  0x084760u, 128u,  {64, 0, 0, 0}, 1 },
        // 7-branch conv_fused
        { "conv_fused.branch0.weight", 0x08D8A0u, 18432u, {16, 64, 3, 3}, 4 },
        { "conv_fused.branch0.bias",   0x0920A0u, 32u,    {16, 0, 0, 0}, 1 },
        { "conv_fused.branch1.weight", 0x08B480u, 9216u,  {16, 32, 3, 3}, 4 },
        { "conv_fused.branch1.bias",   0x08D880u, 32u,    {16, 0, 0, 0}, 1 },
        { "conv_fused.branch2.weight", 0x089060u, 9216u,  {16, 32, 3, 3}, 4 },
        { "conv_fused.branch2.bias",   0x08B460u, 32u,    {16, 0, 0, 0}, 1 },
        { "conv_fused.branch3.weight", 0x087E40u, 4608u,  {16, 16, 3, 3}, 4 },
        { "conv_fused.branch3.bias",   0x089040u, 32u,    {16, 0, 0, 0}, 1 },
        { "conv_fused.branch4.weight", 0x086C20u, 4608u,  {16, 16, 3, 3}, 4 },
        { "conv_fused.branch4.bias",   0x087E20u, 32u,    {16, 0, 0, 0}, 1 },
        { "conv_fused.branch5.weight", 0x085A00u, 4608u,  {16, 16, 3, 3}, 4 },
        { "conv_fused.branch5.bias",   0x086C00u, 32u,    {16, 0, 0, 0}, 1 },
        { "conv_fused.branch6.weight", 0x0847E0u, 4608u,  {16, 16, 3, 3}, 4 },
        { "conv_fused.branch6.bias",   0x0859E0u, 32u,    {16, 0, 0, 0}, 1 },
        // Projections
        { "conv_proj1.weight", 0x0920C0u, 28672u,  {128, 112, 1, 1}, 4 },
        { "conv_proj1.bias",   0x0990C0u, 256u,    {128, 0, 0, 0}, 1 },
        { "conv_proj2.weight", 0x23B1C0u, 589824u, {256, 128, 3, 3}, 4 },
        { "conv_proj2.bias",   0x2CB1C0u, 512u,    {256, 0, 0, 0}, 1 },
        // Stage 1 decoder
        { "stage1.conv_out1.weight", 0x90F3C0u, 26496u, {64, 23, 3, 3}, 4 },
        { "stage1.conv_out1.bias",   0x915B40u, 128u,   {64, 0, 0, 0}, 1 },
        { "stage1.conv_out1.prelu",  0x915BC0u, 128u,   {64, 0, 0, 0}, 1 },
        { "stage1.conv_out2.weight", 0x915C40u, 73728u, {64, 64, 3, 3}, 4 },
        { "stage1.conv_out2.bias",   0x927C40u, 128u,   {64, 0, 0, 0}, 1 },
        { "stage1.conv_out2.prelu",  0x927CC0u, 128u,   {64, 0, 0, 0}, 1 },
        { "stage1.conv_out3.weight", 0x927D40u, 13824u, {12, 64, 3, 3}, 4 },
        { "stage1.conv_out3.bias",   0x04A608u, 24u,    {12, 0, 0, 0}, 1 },
        // Stage 2 decoder
        { "stage2.conv_out1_b.weight", 0x92B340u, 44928u, {64, 39, 3, 3}, 4 },
        { "stage2.conv_out1_b.bias",   0x9362C0u, 128u,   {64, 0, 0, 0}, 1 },
        { "stage2.conv_out1_b.prelu",  0x936340u, 128u,   {64, 0, 0, 0}, 1 },
        { "stage2.conv_out2.weight",   0x9363C0u, 73728u, {64, 64, 3, 3}, 4 },
        { "stage2.conv_out2.bias",     0x9483C0u, 128u,   {64, 0, 0, 0}, 1 },
        { "stage2.conv_out2.prelu",    0x948440u, 128u,   {64, 0, 0, 0}, 1 },
        { "stage2.conv_out3.weight",   0x9484C0u, 13824u, {12, 64, 3, 3}, 4 },
        { "stage2.conv_out3.bias",     0x94BAC0u, 24u,    {12, 0, 0, 0}, 1 },
    };

    for (const auto& s : kConvTensors) {
        FgxTensor t;
        t.dims.assign(s.dims.begin(), s.dims.begin() + s.rank);
        t.fp16.resize(s.byteSize / sizeof(uint16_t));
        std::memcpy(t.fp16.data(), model.bytes + s.fileOffset, s.byteSize);
        outWeights.emplace(s.name, std::move(t));
    }

    // 4x attn1 blocks (C=128, H=4, stride 0x68800 starting at 0x0991C0)
    for (uint32_t i = 0; i < 4u; ++i) {
        const uint32_t base = 0x0991C0u + i * 0x68800u;
        const std::string p = "attn1." + std::to_string(i);
        addTensor(p + ".norm1.weight",      base + 0x00000u, 256u,    { 128 });
        addTensor(p + ".attn.rel_pos_bias", base + 0x00100u, 32768u,  { 4, 64, 64 });
        addTensor(p + ".attn.qkv.weight",   base + 0x08100u, 98304u,  { 384, 128 });
        addTensor(p + ".attn.proj.weight",  base + 0x20100u, 32768u,  { 128, 128 });
        addTensor(p + ".attn.proj.bias",    base + 0x28100u, 256u,    { 128 });
        addTensor(p + ".norm2.weight",      base + 0x28200u, 256u,    { 128 });
        addTensor(p + ".mlp.fc1.weight",    base + 0x28300u, 131072u, { 512, 128 });
        addTensor(p + ".mlp.fc1.bias",      base + 0x48300u, 1024u,   { 512 });
        addTensor(p + ".mlp.fc2.weight",    base + 0x48700u, 131072u, { 128, 512 });
        addTensor(p + ".mlp.fc2.bias",      base + 0x68700u, 256u,    { 128 });
    }

    // 4x attn2 blocks (C=256, H=8, stride 0x191000 starting at 0x2CB3C0)
    for (uint32_t i = 0; i < 4u; ++i) {
        const uint32_t base = 0x2CB3C0u + i * 0x191000u;
        const std::string p = "attn2." + std::to_string(i);
        addTensor(p + ".norm1.weight",      base + 0x000000u, 512u,    { 256 });
        addTensor(p + ".attn.rel_pos_bias", base + 0x000200u, 65536u,  { 8, 64, 64 });
        addTensor(p + ".attn.qkv.weight",   base + 0x010200u, 393216u, { 768, 256 });
        addTensor(p + ".attn.proj.weight",  base + 0x070200u, 131072u, { 256, 256 });
        addTensor(p + ".attn.proj.bias",    base + 0x090200u, 512u,    { 256 });
        addTensor(p + ".norm2.weight",      base + 0x090400u, 512u,    { 256 });
        addTensor(p + ".mlp.fc1.weight",    base + 0x090600u, 524288u, { 1024, 256 });
        addTensor(p + ".mlp.fc1.bias",      base + 0x110600u, 2048u,   { 1024 });
        addTensor(p + ".mlp.fc2.weight",    base + 0x110E00u, 524288u, { 256, 1024 });
        addTensor(p + ".mlp.fc2.bias",      base + 0x190E00u, 512u,    { 256 });
    }

    if (outWeights.size() != 138u) {
        error = "Internal FGX_Medium tensor count mismatch";
        outWeights.clear();
        return false;
    }
    return true;
}

} // namespace kaneplay::vfg
