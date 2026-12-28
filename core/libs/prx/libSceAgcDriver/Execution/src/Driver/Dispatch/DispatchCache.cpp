#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Dispatch/DispatchCache.hpp"
#include "ControlFlow/GraphBuilder.hpp"
#include "Optimization/SrtWalker.hpp"
#include <algorithm>
#include <cassert>
#include <cstdlib>

namespace AgcDriver::DriverDetail {

namespace {

std::uint64_t AdmissionHash(std::uint64_t identity) {
    identity ^= identity >> 32;
    identity *= 0x9e3779b97f4a7c15ull;
    return identity ^ (identity >> 32);
}

}

DispatchAdmission::Decision DispatchAdmission::Decide(std::uint64_t identity) {
    const auto hash = AdmissionHash(identity);
    const auto tag = hash & ~StateMask;
    auto& slot = slots[hash % slots.size()];
    auto value = slot.load(std::memory_order_relaxed);
    for (;;) {
        const auto state = value & StateMask;
        if ((value & ~StateMask) != tag || state < Warmup) return Decision::Admit;
        const auto next = state == Warmup + ProbePeriod - 1 ? Warmup : state + 1;
        if (slot.compare_exchange_weak(value, tag | next, std::memory_order_relaxed)) {
            return next == Warmup ? Decision::Probe : Decision::Skip;
        }
    }
}

void DispatchAdmission::Inserted(std::uint64_t identity) {
    const auto hash = AdmissionHash(identity);
    const auto tag = hash & ~StateMask;
    auto& slot = slots[hash % slots.size()];
    auto value = slot.load(std::memory_order_relaxed);
    for (;;) {
        const auto state = (value & ~StateMask) == tag ? value & StateMask : 0;
        if (state >= Warmup || slot.compare_exchange_weak(value, tag | (state + 1), std::memory_order_relaxed)) return;
    }
}

void DispatchAdmission::Hit(std::uint64_t identity) {
    const auto hash = AdmissionHash(identity);
    const auto tag = hash & ~StateMask;
    auto& slot = slots[hash % slots.size()];
    auto value = slot.load(std::memory_order_relaxed);
    while ((value & ~StateMask) == tag && value != tag &&
           !slot.compare_exchange_weak(value, tag, std::memory_order_relaxed)) {}
}

void Driver::noteDispatchAdmissionHit(DispatchVariant& variant, bool profile) {
    if (variant.admissionIdentity == 0) return;
    dispatchAdmission.Hit(variant.admissionIdentity);
    if (profile && variant.admissionProbe) {
        variant.admissionProbe = false;
        ++entryCounters.admissionProbeHits;
    }
}

bool Driver::stampValidate() {
    static const bool stamp = std::getenv("APS5_DISPATCH_STAMP_VALIDATE") != nullptr;
    return stamp;
}

bool Driver::dataHits() {
    static const bool hits = std::getenv("APS5_NO_DATA_HITS") == nullptr && VulkanDevice::TemplateDataRefresh();
    return hits;
}

bool Driver::verifyDataHits() {
    static const bool verify = std::getenv("APS5_VERIFY_DATA_HITS") != nullptr;
    return verify;
}

std::size_t Driver::dispatchVariants() {
    static const std::size_t variants = [] {
        if (stampValidate()) return std::size_t{1};
        const char* text = std::getenv("APS5_DISPATCH_VARIANTS");
        const auto parsed = text != nullptr ? std::strtoull(text, nullptr, 10) : 4ull;
        return static_cast<std::size_t>(std::clamp<unsigned long long>(parsed, 1, MaxDispatchVariants));
    }();
    return variants;
}

bool Driver::insertCompare() {
    static const bool compare = std::getenv("APS5_INSERT_COMPARE") != nullptr;
    return compare;
}

std::size_t Driver::dispatchCacheEntries() {
    static const std::size_t entries = [] {
        const char* text = std::getenv("APS5_DISPATCH_CACHE_ENTRIES");
        const auto parsed = text != nullptr ? std::strtoull(text, nullptr, 10) : 0ull;
        if (parsed != 0) return static_cast<std::size_t>(parsed);
        if (stampValidate()) return std::size_t{4096};
        constexpr std::uint64_t EntryBytes = 4096;
        constexpr std::size_t MaximumEntries = 262144;
        const std::size_t floor = dispatchVariants() > 2 ? std::size_t{8192} : std::size_t{16384};
        const auto scaled = static_cast<std::size_t>(std::min<std::uint64_t>(DispatchCacheBytes() / EntryBytes, MaximumEntries));
        return std::max(floor, scaled);
    }();
    return entries;
}

std::uint64_t Driver::DispatchCacheBytes() {
    static const std::uint64_t bytes = [] {
        const char* text = std::getenv("APS5_DISPATCH_CACHE_BYTES");
        const auto parsed = text != nullptr ? std::strtoull(text, nullptr, 10) : 0ull;
        return parsed != 0 ? static_cast<std::uint64_t>(parsed) : std::uint64_t{1} << 30u;
    }();
    return bytes;
}

EntryCounters Driver::DispatchCacheCounters() {
    std::lock_guard lock(dispatchCacheMutex);
    return entryCounters;
}

Driver::DispatchCacheFootprint Driver::DispatchCacheSize() {
    std::lock_guard lock(dispatchCacheMutex);
    return {dispatchCache.size(), dispatchCacheVariantBytes};
}

std::uint64_t Driver::variantBytes(const DispatchVariant& variant) {
    const auto held = [](const auto& values) { return static_cast<std::uint64_t>(values.capacity() * sizeof(values[0])); };
    auto bytes = sizeof(DispatchVariant) + held(variant.runs) + held(variant.words) + held(variant.shared) + held(variant.dataPositions) + held(variant.dataSlots) + held(variant.runBases) + held(variant.shaderDataPatches) + held(variant.captured) + held(variant.spans) + held(variant.chunks) + (variant.registeredViews != nullptr ? held(*variant.registeredViews) : 0u) + (variant.vertexInfo != nullptr ? sizeof(ShaderRecompiler::ShaderVertexStageInfo) : 0) + (variant.memory != nullptr ? variant.memory->Bytes() : 0);
    if (variant.linking != nullptr) {
        const auto& link = *variant.linking;
        bytes += sizeof(link) + held(link.callees) + held(link.code) + held(link.tableUserData) + held(link.dependencies);
        for (const auto& code : link.code) bytes += held(code);
        for (const auto& dependency : link.dependencies) bytes += sizeof(*dependency) + held(dependency->words) + held(dependency->runs) + (dependency->stamp != nullptr ? sizeof(*dependency->stamp) : 0u);
        if (link.linked != nullptr) bytes += sizeof(*link.linked) + held(link.linked->code) + held(link.linked->fallbacks);
    }
    return bytes;
}

bool Driver::DispatchCacheSharedPages() {
    static const bool shared = std::getenv("APS5_NO_DISPATCH_CACHE_SHARED_PAGES") == nullptr;
    return shared;
}

void Driver::ShareDispatchWords(DispatchVariant& variant) {
    if (variant.linking == nullptr && !stampValidate() && DispatchCacheSharedPages()) ShareCapturedWords(variant);
}

CapturedChunkFootprint Driver::DispatchCacheChunks() {
    std::lock_guard lock(dispatchCacheMutex);
    return dispatchCacheChunks.Footprint();
}

void Driver::accountVariant(const DispatchVariant& variant, bool added) {
    auto bytes = variantBytes(variant) + dispatchCacheChunks.Account(variant, added);
    if (const auto* result = variant.compiled.get(); result != nullptr) {
        if (added) {
            if (dispatchCacheResultReferences[result]++ == 0) bytes += ShaderRecompiler::MetadataBytes(*result);
        } else {
            const auto found = dispatchCacheResultReferences.find(result);
            assert(found != dispatchCacheResultReferences.end());
            if (--found->second == 0) {
                bytes += ShaderRecompiler::MetadataBytes(*result);
                dispatchCacheResultReferences.erase(found);
            }
        }
    }
    if (added) {
        ++dispatchCacheVariants;
        dispatchCacheVariantBytes += bytes;
    } else {
        --dispatchCacheVariants;
        dispatchCacheVariantBytes -= bytes;
    }
}

void Driver::eraseDispatchEntry(std::unordered_map<std::uint64_t, std::shared_ptr<DispatchEntry>>::iterator it) {
    for (const auto& variant : it->second->variants) accountVariant(*variant, false);
    dispatchOrder.erase(it->second->order);
    dispatchCache.erase(it);
}

}
