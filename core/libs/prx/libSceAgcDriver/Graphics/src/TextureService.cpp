#include "prx/libSceAgcDriver/Graphics/include/TextureService.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Graphics/include/ParallelCompare.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Recorder.hpp"
#include "prx/libSceAgcDriver/Graphics/include/RuntimeSwitches.hpp"
#include "BindlessImageAbi.hpp"
#include "Recompiler.hpp"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <functional>
#include <limits>
#include <numeric>
#include <ranges>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <utility>

namespace AgcDriver::Graphics {

namespace {

namespace Abi = ShaderRecompiler::DeviceImageTableAbi;
namespace Heap = ShaderRecompiler::BindlessImageAbi;

std::atomic<std::uint64_t> oldPathNanoseconds{0};

auto ProjectRecordKeys(std::span<const std::uint32_t> words, const Heap::TableUses& uses, std::uint32_t record) {
    const auto offset = static_cast<std::size_t>(record) * Abi::DescriptorWords;
    std::span<const Heap::TableUse> activeUses;
    if (words.size() >= offset + Abi::DescriptorWords) {
        words = words.subspan(offset, Abi::DescriptorWords);
        if (!std::ranges::all_of(words, [](std::uint32_t word) { return word == 0xffffffffu; })) activeUses = uses.Values();
    }
    return activeUses | std::views::transform([words](const Heap::TableUse& use) {
        const auto descriptor = std::span<const std::uint32_t, Abi::DescriptorWords>(words.data(), Abi::DescriptorWords);
        return Heap::MakeKey(descriptor, use.interfaceId, use.samplerClass, use.sampler);
    });
}

std::size_t PartsOf(std::size_t count, std::size_t perPart) {
    return perPart == 0u || count <= perPart ? 1u : (count + perPart - 1u) / perPart;
}

template <typename Visit>
void VisitParts(std::size_t count, std::size_t parts, const Visit& visit) {
    if (parts == 1u) {
        visit(std::size_t{0}, std::size_t{0}, count);
        return;
    }
    std::vector<std::exception_ptr> errors(parts);
    const std::function<void(std::size_t)> task = [&](std::size_t part) {
        try {
            visit(part, count * part / parts, count * (part + 1u) / parts);
        } catch (...) {
            errors[part] = std::current_exception();
        }
    };
    if (!ParallelRun(parts, task)) {
        for (std::size_t part = 0; part < parts; ++part) task(part);
    }
    for (const auto& error : errors) {
        if (error != nullptr) std::rethrow_exception(error);
    }
}

std::uint64_t Elapsed(std::chrono::steady_clock::time_point started) {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
}

std::uint64_t EnvironmentNumber(const char* name, std::uint64_t fallback) {
    const char* value = std::getenv(name);
    if (value == nullptr || *value == '\0') return fallback;
    Require(std::isdigit(static_cast<unsigned char>(*value)) != 0 || (*value == '+' && std::isdigit(static_cast<unsigned char>(value[1])) != 0), std::string(name) + " is not an unsigned decimal number: " + value);
    errno = 0;
    char* end = nullptr;
    const auto parsed = std::strtoull(value, &end, 10);
    Require(errno == 0 && end != value && end != nullptr && *end == '\0', std::string(name) + " is not an unsigned decimal number: " + value);
    return parsed;
}

double Milliseconds(std::uint64_t nanoseconds) {
    return static_cast<double>(nanoseconds) / 1.0e6;
}

constexpr std::array<const char*, static_cast<std::size_t>(BindlessRefusalKind::Count)> RefusalKindNames{"storage", "msaa", "compare", "unmapped", "no-mode", "sampler", "interface", "border-table", "other"};

static_assert(TextureService::MaxRejectionDetails + 1u < Abi::FaultFlag, "a fault record must be able to name every retained rejection");

std::string RejectionDetail(const DeviceImageKeys::Key& key, const std::string& reason) {
    std::string message = "(words";
    for (std::uint32_t word = 0; word < Abi::DescriptorWords; ++word) {
        char text[12];
        std::snprintf(text, sizeof(text), " %08x", key[word]);
        message += text;
    }
    if (key[Abi::SamplerClassWord] != Heap::NoSamplerClass) {
        char text[40];
        std::snprintf(text, sizeof(text), ", sampler class 0x%08x, S#", key[Abi::SamplerClassWord]);
        message += text;
        for (std::uint32_t word = 0; word < Abi::SamplerWords; ++word) {
            std::snprintf(text, sizeof(text), " %08x", key[Abi::SamplerWord + word]);
            message += text;
        }
    }
    return message + "): rejected by the driver: " + reason;
}

std::string NormalizedReason(std::string_view reason) {
    std::string normalized;
    for (std::size_t index = 0; index < reason.size();) {
        if (reason.substr(index, 2) == "0x") {
            index += 2u;
            while (index < reason.size() && std::isxdigit(static_cast<unsigned char>(reason[index])) != 0) ++index;
            normalized += '#';
            continue;
        }
        if (std::isdigit(static_cast<unsigned char>(reason[index])) != 0) {
            while (index < reason.size() && std::isdigit(static_cast<unsigned char>(reason[index])) != 0) ++index;
            normalized += '#';
            continue;
        }
        normalized += reason[index++];
    }
    return normalized;
}

bool KeyMatchesUse(const DeviceImageKeys::Key& key, const BindlessUse& use) {
    const auto interfaceId = static_cast<std::uint64_t>(key[Abi::InterfaceWord]) | (static_cast<std::uint64_t>(key[Abi::InterfaceWord + 1u]) << 32u);
    if (interfaceId != use.interfaceId || key[Abi::SamplerClassWord] != use.samplerClass) return false;
    return use.samplerClass == Heap::TableSamplerClass || std::equal(use.sampler.begin(), use.sampler.end(), key.begin() + Abi::SamplerWord);
}

constexpr std::size_t RefusedModeSlots = std::size_t{1} << 20u;
constexpr std::uint32_t EagerRefusalRecords = 4096u;

std::uint64_t ModeRefusalTag(const DeviceImageKeys::Key& key) {
    constexpr std::uint64_t Multiplier = 0x9e3779b97f4a7c15ull;
    static_assert(Abi::DescriptorWords % 2u == 0u);
    auto tag = static_cast<std::uint64_t>(key[Abi::InterfaceWord]) | (static_cast<std::uint64_t>(key[Abi::InterfaceWord + 1u]) << 32u);
    for (std::uint32_t word = 0; word < Abi::DescriptorWords; word += 2u) {
        tag = (tag ^ (static_cast<std::uint64_t>(key[word]) | (static_cast<std::uint64_t>(key[word + 1u]) << 32u))) * Multiplier;
        tag ^= tag >> 32u;
    }
    return tag | 1u;
}

}

BindlessRefusalKind ClassifyBindlessRefusal(std::string_view reason) {
    const auto has = [&](std::string_view text) { return reason.find(text) != std::string_view::npos; };
    if (has("storage image read or written through the bindless heap")) return BindlessRefusalKind::Storage;
    if (has("multisampled image read through the bindless heap")) return BindlessRefusalKind::Multisample;
    if (has("comparison sampling of a color texture")) return BindlessRefusalKind::ColorCompare;
    if (has("is not mapped")) return BindlessRefusalKind::Unmapped;
    if (has("matches no runtime mode")) return BindlessRefusalKind::NoMode;
    if (has("which no compiled program registered")) return BindlessRefusalKind::Interface;
    if (has("reads border color table entry")) return BindlessRefusalKind::BorderTable;
    if (has("sampler") || has("ANISO_OVERRIDE")) return BindlessRefusalKind::Sampler;
    return BindlessRefusalKind::Other;
}

std::size_t TextureService::KeyHash::operator()(const DeviceImageKeys::Key& key) const noexcept {
    return Abi::Hash(key);
}

std::uint64_t BindlessOldPathNanoseconds() {
    return oldPathNanoseconds.load(std::memory_order_relaxed);
}

void AddBindlessOldPathNanoseconds(std::uint64_t nanoseconds) {
    oldPathNanoseconds.fetch_add(nanoseconds, std::memory_order_relaxed);
}

std::vector<std::pair<std::uint64_t, std::uint64_t>> BindlessReadableRanges(const ShaderRecompiler::RecompileResult& program) {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
    if (!program.bindlessHeap) return ranges;
    for (const auto& [base, bytes] : program.imageTableRanges) {
        if (base != 0u && bytes != 0u) ranges.emplace_back(base, bytes);
    }
    for (const auto& table : program.bindlessTables) {
        if (table.records != 0u) ranges.emplace_back(table.base, static_cast<std::uint64_t>(table.records - 1u) * table.stride + table.dwords * 4u);
    }
    return ranges;
}

void PrimeBindlessTables(const Context& context, std::span<const BindlessTableRegistration> tables) {
    if (context.textureService == nullptr) return;
    for (const auto& registration : tables) static_cast<void>(context.textureService->Register(registration));
}

void ServeBindlessTables(const Context& context, Recorder& recorder, std::span<const BindlessTableRegistration> tables) {
    if (context.textureService == nullptr) return;
    std::vector<std::uint64_t> served;
    served.reserve(tables.size());
    for (const auto& registration : tables) served.push_back(context.textureService->Register(registration));
    context.textureService->Serve(served, recorder);
}

bool BindlessStatsRequested() {
    static const bool requested = [] {
        const auto enabled = [](const char* value) {
            return value != nullptr && value[0] != '\0' && std::string_view(value) != "0";
        };
        return enabled(std::getenv("APS5_BINDLESS_STATS")) || enabled(std::getenv("APS5_PROFILE_DRAW"));
    }();
    return requested;
}

TextureService::Options TextureService::OptionsFromEnvironment(std::uint64_t defaultBudgetBytes) {
    Options options;
    const char* lazy = std::getenv("APS5_BINDLESS_LAZY");
    options.lazy = lazy != nullptr && std::string_view(lazy) == "1";
    options.commitChunk = static_cast<std::uint32_t>(std::clamp<std::uint64_t>(EnvironmentNumber("APS5_BINDLESS_COMMIT_CHUNK", options.commitChunk), 1u, std::numeric_limits<std::uint32_t>::max()));
    const auto budgetMib = EnvironmentNumber("APS5_BINDLESS_BUDGET_MIB", defaultBudgetBytes >> 20u);
    options.budgetBytes = budgetMib > (std::numeric_limits<std::uint64_t>::max() >> 20u) ? std::numeric_limits<std::uint64_t>::max() : (budgetMib << 20u);
    options.idleSubmits = EnvironmentNumber("APS5_BINDLESS_IDLE_SUBMITS", options.idleSubmits);
    options.keepPresents = std::max<std::uint64_t>(1u, EnvironmentNumber("APS5_BINDLESS_KEEP_PRESENTS", options.keepPresents));
    options.wholeTableWalks = std::getenv("APS5_NO_BINDLESS_DIFF") != nullptr;
    options.wholeSurfaceChecks = std::getenv("APS5_NO_SERVED_RANGES") != nullptr;
    options.tableProofsOnly = std::getenv("APS5_NO_SURFACE_PROOFS") != nullptr;
    if (std::getenv("APS5_NO_PARALLEL_TABLE_WALKS") != nullptr) options.recordsPerPart = options.keysPerPart = 0u;
    if (std::getenv("APS5_NO_LAZY_REFUSALS") == nullptr) options.eagerRefusalRecords = EagerRefusalRecords;
    return options;
}

TextureService::TextureService(BindlessTable& table, std::shared_ptr<BindlessResolver> resolver, std::shared_ptr<BindlessMemory> memory, Options options) : table(table), resolver(std::move(resolver)), memory(std::move(memory)), options(options) {
    Require(this->resolver != nullptr && this->memory != nullptr, "the texture service needs a resolver and a guest memory view");
    mappingSerial = this->memory->MappingSerial();
    refusalMappingSerial = mappingSerial;
    budgetBytes = this->options.budgetBytes;
    fallbackBytes = this->options.budgetBytes;
    if (options.worker) worker = std::thread([this] { workerLoop(); });
}

TextureService::~TextureService() {
    StopAndJoinWorker();
}

void TextureService::StopAndJoinWorker() {
    StopWorker();
    if (worker.joinable()) worker.join();
}

void TextureService::StopWorker() {
    {
        std::lock_guard lock(mutex);
        stopping = true;
    }
    changed.notify_all();
}

bool TextureService::WorkerRunning() const {
    std::lock_guard lock(mutex);
    return worker.joinable() && !stopping;
}

std::uint64_t TextureService::Register(const BindlessTableRegistration& registration) {
    Require(registration.records != 0 && registration.dwords != 0u && registration.dwords <= Abi::DescriptorWords && registration.stride >= registration.dwords * 4u && registration.stride % 4u == 0u && !registration.uses.empty(), "a bindless table registration needs records, 1-8 T# dwords, a stride of at least those dwords in whole dwords and at least one use");
    std::lock_guard lock(mutex);
    if (const auto found = ids.find(registration); found != ids.end()) return found->second;
    const auto id = nextId++;
    auto& tracked = tables[id];
    tracked.id = id;
    tracked.registration = registration;
    tracked.tableSampled = std::ranges::any_of(registration.uses, [](const BindlessUse& use) { return use.samplerClass == Heap::TableSamplerClass; });
    tracked.span = static_cast<std::uint64_t>(registration.records - 1u) * registration.stride + registration.dwords * 4u;
    tracked.firstPage = registration.base & ~(PageBytes - 1u);
    tracked.registeredAt = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    tracked.evictionEpoch = evictionEpoch;
    ids.emplace(registration, id);
    ++victimEpoch;
    ++totals.registered;
    if (options.lazy) {
        tracked.state = TableState::Done;
        tracked.primedSerial = std::max<std::uint64_t>(seenSerial, 1u);
        return id;
    }
    queue.push_back(id);
    changed.notify_all();
    return id;
}

std::vector<BindlessTableRegistration> TextureService::Registrations() const {
    std::lock_guard lock(mutex);
    std::vector<BindlessTableRegistration> result;
    result.reserve(tables.size());
    for (const auto& [id, tracked] : tables) result.push_back(tracked.registration);
    return result;
}

bool TextureService::Primed(std::uint64_t id) const {
    std::lock_guard lock(mutex);
    const auto found = tables.find(id);
    return found != tables.end() && found->second.state == TableState::Done;
}

bool TextureService::WaitPrimed(std::uint64_t id, std::uint32_t milliseconds) {
    Lock lock(mutex);
    return changed.wait_for(lock, std::chrono::milliseconds(milliseconds), [&] {
        const auto found = tables.find(id);
        return found == tables.end() || found->second.state == TableState::Done;
    });
}

std::vector<DeviceImageKeys::Key> TextureService::recordKeys(const Tracked& tracked, std::uint32_t record) const {
    auto projected = ProjectRecordKeys(tracked.words, tracked.registration.uses, record);
    std::vector<DeviceImageKeys::Key> keys;
    keys.reserve(projected.size());
    for (auto key : projected) keys.push_back(key);
    return keys;
}

BindlessPrepared TextureService::prepare(const DeviceImageKeys::Key& key) {
    const auto serial = memory->MappingSerial();
    if (Abi::NullDescriptor(key[0], key[1])) {
        BindlessPrepared null;
        null.key = key;
        null.settled = DeviceImageValue{};
        null.mappingSerial = serial;
        return null;
    }
    try {
        auto prepared = resolver->Prepare(key);
        prepared.key = key;
        prepared.mappingSerial = serial;
        return prepared;
    } catch (const BindlessKeyRefusal& error) {
        BindlessPrepared refused;
        refused.key = key;
        refused.refusal = error.what();
        refused.permanent = true;
        return refused;
    } catch (const std::runtime_error& error) {
        BindlessPrepared refused;
        refused.key = key;
        refused.refusal = error.what();
        refused.mappingSerial = serial;
        return refused;
    }
}

std::vector<BindlessPrepared> TextureService::prepareKeys(std::span<const DeviceImageKeys::Key> keys) {
    std::vector<BindlessPrepared> prepared(keys.size());
    VisitParts(keys.size(), PartsOf(keys.size(), options.keysPerPart), [&](std::size_t, std::size_t first, std::size_t last) {
        for (auto index = first; index < last; ++index) prepared[index] = prepare(keys[index]);
    });
    return prepared;
}

std::vector<DeviceImageKeys::Key> TextureService::unknownKeys(const Tracked& shape, bool lazyRefusals) {
    constexpr std::size_t RecordsPerHold = 16384u;
    const std::size_t records = shape.registration.records;
    std::set<DeviceImageKeys::Key> seen;
    std::vector<DeviceImageKeys::Key> wanted;
    for (std::size_t begin = 0; begin < records; begin += RecordsPerHold) {
        const auto count = std::min(RecordsPerHold, records - begin);
        std::vector<std::vector<DeviceImageKeys::Key>> parts(PartsOf(count, options.recordsPerPart));
        {
            std::lock_guard lock(mutex);
            VisitParts(count, parts.size(), [&](std::size_t part, std::size_t first, std::size_t last) {
                std::vector<DeviceImageKeys::Key> mine;
                for (auto record = begin + first; record < begin + last; ++record) {
                    for (const auto& key : ProjectRecordKeys(shape.words, shape.registration.uses, static_cast<std::uint32_t>(record))) {
                        if ((!lazyRefusals || !refusedMode(key)) && !entries.contains(key)) mine.push_back(key);
                    }
                }
                parts[part] = std::move(mine);
            });
        }
        for (const auto& part : parts) {
            for (const auto& key : part) {
                if (seen.insert(key).second) wanted.push_back(key);
            }
        }
    }
    return wanted;
}

TextureService::TableReadJob TextureService::beginRead(Tracked& tracked) {
    TableReadJob job{tracked.id, tracked.readTicket + 1u, tracked.span, tracked.firstPage, tracked.registration, tracked.onDemand};
    tracked.readTicket = job.ticket;
    tracked.state = TableState::Reading;
    return job;
}

bool TextureService::failRead(const TableReadJob& job) {
    const auto found = tables.find(job.id);
    if (found == tables.end() || found->second.state != TableState::Reading || found->second.readTicket != job.ticket) return false;
    found->second.state = TableState::Queued;
    changed.notify_all();
    return true;
}

bool TextureService::readTable(TableReadJob& job) {
    const auto started = std::chrono::steady_clock::now();
    const auto mapping = memory->MappingSerial();
    Tracked shape;
    shape.registration = std::move(job.registration);
    const auto& registration = shape.registration;
    const auto pages = static_cast<std::size_t>((registration.base + job.span - job.firstPage + PageBytes - 1u) / PageBytes);
    std::vector<std::uint32_t> words(static_cast<std::size_t>(registration.records) * Abi::DescriptorWords, 0u);
    const auto generation = memory->Collect(registration.base, static_cast<std::size_t>(job.span));
    bool mapped = registration.dwords == Abi::DescriptorWords && registration.stride == Abi::DescriptorWords * 4u && memory->Read(registration.base, words);
    if (!mapped) {
        std::fill(words.begin(), words.end(), 0u);
        for (std::uint32_t record = 0; record < registration.records; ++record) {
            const auto slot = std::span<std::uint32_t>(words).subspan(static_cast<std::size_t>(record) * Abi::DescriptorWords, registration.dwords);
            if (memory->Read(registration.base + static_cast<std::uint64_t>(record) * registration.stride, slot)) mapped = true;
            else std::fill(slot.begin(), slot.end(), 0u);
        }
    }
    shape.words = std::move(words);
    const bool lazyRefusals = registration.records > options.eagerRefusalRecords;
    auto prepared = prepareKeys(job.onDemand ? std::vector<DeviceImageKeys::Key>{} : unknownKeys(shape, lazyRefusals));
    std::lock_guard lock(mutex);
    const auto found = tables.find(job.id);
    if (found == tables.end() || found->second.state != TableState::Reading || found->second.readTicket != job.ticket) return false;
    auto& tracked = found->second;
    if (lazyRefusals) dropModeRefusals(prepared);
    tracked.words = std::move(shape.words);
    ++victimEpoch;
    tracked.surfaceEpoch = ~std::uint64_t{0};
    tracked.bound = false;
    tracked.rewritten.clear();
    tracked.named.clear();
    ++tracked.bindTicket;
    tracked.pageGenerations.assign(pages, generation);
    tracked.oldest = generation;
    tracked.readMapping = mapping;
    tracked.pending = std::move(prepared);
    tracked.unmapped = !mapped;
    tracked.perUseEpoch = ~std::uint64_t{0};
    if (tracked.state != TableState::Prepared) ++preparedTables;
    tracked.state = TableState::Prepared;
    tracked.primerNanoseconds += Elapsed(started);
    totals.primedRecords += registration.records;
    totals.primedKeys += tracked.pending.size();
    changed.notify_all();
    return true;
}

void TextureService::workerLoop() {
    std::uint64_t lastAttempted = 0;
    while (true) {
        Lock lock(mutex);
        changed.wait_for(lock, std::chrono::milliseconds(4), [&] { return stopping || !queue.empty(); });
        if (stopping) return;
        if (!queue.empty()) {
            const auto id = queue.front();
            queue.pop_front();
            for (std::uint32_t attempt = 0; attempt < 2u; ++attempt) {
                auto found = tables.find(id);
                if (found == tables.end() || found->second.state != TableState::Queued) break;
                std::optional<TableReadJob> job;
                try {
                    job.emplace(beginRead(found->second));
                    lock.unlock();
                    const bool published = readTable(*job);
                    lock.lock();
                    if (published) ++totals.workerPrepared;
                    break;
                } catch (const std::exception&) {
                    if (!lock.owns_lock()) lock.lock();
                    if (job.has_value() && failRead(*job) && attempt == 1u) queue.push_back(id);
                    if (changed.wait_for(lock, std::chrono::milliseconds(4), [&] { return stopping; })) return;
                }
            }
            continue;
        }
        try {
            stageMisses(lock);
        } catch (const std::exception& error) {
            std::fprintf(stderr, "[bindless] texture service miss preparation: %s\n", error.what());
            continue;
        }
        const bool work = !missBatches.empty() || preparedTables != 0;
        lock.unlock();
        if (!work) continue;
        auto& gpu = GuestMemory::GpuMutex();
        if (!gpu.try_lock()) continue;
        try {
            lock.lock();
            const bool stopped = stopping;
            lock.unlock();
            if (stopped) {
                gpu.unlock();
                return;
            }
            if (auto* recorder = Recorder::Active(); recorder != nullptr) {
                lock.lock();
                retireNow(*recorder);
                const auto prepared = [](const auto& item) { return item.second.state == TableState::Prepared; };
                const auto split = tables.upper_bound(lastAttempted);
                auto candidate = std::find_if(split, tables.end(), prepared);
                if (candidate == tables.end()) {
                    candidate = std::find_if(tables.begin(), split, prepared);
                    if (candidate == split) candidate = tables.end();
                }
                if (candidate != tables.end()) {
                    lastAttempted = candidate->first;
                    auto& tracked = candidate->second;
                    const auto before = tracked.pending.size() + totals.postponedKeys;
                    commitTable(tracked, *recorder, lock, options.commitChunk);
                    totals.workerCommitted += before - tracked.pending.size() - totals.postponedKeys;
                } else {
                    commitMisses(*recorder, lock, true);
                }
                lock.unlock();
            }
        } catch (const std::exception& error) {
            std::fprintf(stderr, "[bindless] texture service worker: %s\n", error.what());
        }
        gpu.unlock();
    }
}

BindlessResolution TextureService::settle(const BindlessPrepared& prepared) {
    if (prepared.Refused()) {
        BindlessResolution refused;
        refused.value.fault = 1u;
        return refused;
    }
    if (prepared.settled.has_value()) {
        BindlessResolution settled;
        settled.value = *prepared.settled;
        return settled;
    }
    return resolver->Commit(prepared);
}

std::uint32_t TextureService::refuseMode(const BindlessPrepared& prepared) {
    const bool described = rejectionIndex.contains(prepared.key) || cappedRejection == 0u;
    if (reportedModeRefusals.insert(*prepared.modeRefusal).second || described) return refuse(prepared.key, resolver->DescribeModeRefusal(prepared.key), true);
    ++totals.refusals[static_cast<std::size_t>(BindlessRefusalKind::NoMode)];
    ++totals.refused;
    permanentRefusals.insert(prepared.key);
    return cappedRejection;
}

std::uint32_t TextureService::refuse(const DeviceImageKeys::Key& key, const std::string& reason, bool permanent) {
    ++totals.refusals[static_cast<std::size_t>(ClassifyBindlessRefusal(reason))];
    if (permanent) {
        permanentRefusals.insert(key);
    } else {
        permanentRefusals.erase(key);
    }
    if (BindlessStatsRequested()) {
        if (auto normalized = NormalizedReason(reason); reportedReasons.insert(normalized).second) std::fprintf(stderr, "[bindless] refusal reason (first of its kind, %s, %s): %s\n", RefusalKindNames[static_cast<std::size_t>(ClassifyBindlessRefusal(reason))], permanent ? "kept" : "retried on mapping changes", normalized.c_str());
    }
    if (const auto found = rejectionIndex.find(key); found != rejectionIndex.end()) {
        rejections[found->second] = RejectionDetail(key, reason);
        return found->second + 1u;
    }
    if (cappedRejection != 0u) {
        ++totals.refused;
        return cappedRejection;
    }
    if (rejections.size() < MaxRejectionDetails) {
        rejections.push_back(RejectionDetail(key, reason));
        const auto fault = static_cast<std::uint32_t>(rejections.size());
        rejectionIndex.emplace(key, fault - 1u);
        ++totals.refused;
        return fault;
    }
    rejections.push_back("further texture service refusal details were suppressed because the detail cap was reached");
    cappedRejection = static_cast<std::uint32_t>(rejections.size());
    ++totals.refused;
    return cappedRejection;
}

std::uint64_t TextureService::idleSerial(const Recorder& recorder) const {
    const auto open = recorder.OpenSerial();
    return serveSerial != 0u ? std::min(serveSerial, open) : open;
}

void TextureService::reclaimSlots(DescriptorHeap::Array array, Recorder& recorder, Lock& lock) {
    auto& heap = table.Heap();
    heap.Collect(recorder.CompletedThrough());
    if (heap.HasFreeSlot(array)) return;
    if (!evictIdle(recorder, 0u, idleSerial(recorder), 0u, false, array) && heap.PendingReleases() == 0u) return;
    lock.unlock();
    try {
        static_cast<void>(recorder.Commands());
        recorder.Sync();
    } catch (...) {
        lock.lock();
        throw;
    }
    lock.lock();
    heap.Collect(recorder.CompletedThrough());
}

std::uint32_t TextureService::acquireImage(VkImageView view, VkImageLayout layout, Recorder& recorder, Lock& lock) {
    if (view == VK_NULL_HANDLE) return 0u;
    if (!imageSlots.contains(view)) reclaimSlots(DescriptorHeap::Array::SampledImages, recorder, lock);
    auto& ref = imageSlots[view];
    if (ref.references++ == 0u) {
        try {
            ref.slot = table.Heap().AllocateImage(DescriptorHeap::Array::SampledImages, view, layout);
        } catch (...) {
            imageSlots.erase(view);
            throw;
        }
    }
    return ref.slot;
}

std::uint32_t TextureService::acquireSampler(VkSampler sampler, Recorder& recorder, Lock& lock) {
    if (sampler == VK_NULL_HANDLE) return 0u;
    if (!samplerSlots.contains(sampler)) reclaimSlots(DescriptorHeap::Array::Samplers, recorder, lock);
    auto& ref = samplerSlots[sampler];
    if (ref.references++ == 0u) {
        try {
            ref.slot = table.Heap().AllocateSampler(sampler);
        } catch (...) {
            samplerSlots.erase(sampler);
            throw;
        }
    }
    return ref.slot;
}

bool TextureService::freshImageSlot(VkImageView view) const {
    const auto found = imageSlots.find(view);
    return found != imageSlots.end() && found->second.references == 1u;
}

bool TextureService::freshSamplerSlot(VkSampler sampler) const {
    const auto found = samplerSlots.find(sampler);
    return found != samplerSlots.end() && found->second.references == 1u;
}

void TextureService::discard(const BindlessResolution& resolution, Recorder& recorder) {
    if (resolution.owner != nullptr) recorder.Keep(resolution.owner);
    if (resolution.samplerOwner != nullptr) recorder.Keep(resolution.samplerOwner);
}

void TextureService::releaseResolution(const BindlessResolution& resolution, Recorder& recorder, bool imageFresh, bool samplerFresh) {
    const auto serial = recorder.OpenSerial();
    const auto free = [&](DescriptorHeap::Array array, std::uint32_t slot, bool fresh) {
        if (fresh) table.Heap().Rollback(array, slot);
        else table.Heap().Release(array, slot, serial);
    };
    if (resolution.view != VK_NULL_HANDLE) {
        auto found = imageSlots.find(resolution.view);
        Require(found != imageSlots.end() && found->second.references != 0u, "a bindless entry released an image slot it did not hold");
        if (--found->second.references == 0u) {
            free(DescriptorHeap::Array::SampledImages, found->second.slot, imageFresh);
            imageSlots.erase(found);
        }
    }
    if (resolution.sampler != VK_NULL_HANDLE) {
        auto found = samplerSlots.find(resolution.sampler);
        Require(found != samplerSlots.end() && found->second.references != 0u, "a bindless entry released a sampler slot it did not hold");
        if (--found->second.references == 0u) {
            free(DescriptorHeap::Array::Samplers, found->second.slot, samplerFresh);
            samplerSlots.erase(found);
        }
    }
    if (resolution.owner != nullptr) {
        auto found = owners.find(resolution.owner.get());
        if (found != owners.end() && --found->second.references == 0u) {
            pinnedBytes -= std::min(pinnedBytes, found->second.bytes);
            owners.erase(found);
        }
        recorder.Keep(resolution.owner);
    }
    if (resolution.samplerOwner != nullptr) recorder.Keep(resolution.samplerOwner);
}

namespace {

class BindlessKeyTableFull : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

}

void TextureService::insertValue(const DeviceImageKeys::Key& key, const DeviceImageValue& value, Recorder& recorder) {
    if (table.Insert(key, value) != DeviceImageKeys::Insertion::Full) return;
    ++totals.fullEvictions;
    const auto stamp = [&] { return std::array<std::uint64_t, 4>{victimEpoch, surfaceEpoch, evictionEpoch, recorder.OpenSerial()}; };
    if (noVictim != stamp()) {
        const auto wanted = std::max<std::size_t>(1u, entries.size() / 4u);
        while (evictIdle(recorder, wanted, idleSerial(recorder), 0u, false)) {
            if (table.Insert(key, value) != DeviceImageKeys::Insertion::Full) return;
        }
        while (!serving.empty() && evictUnserved(recorder, wanted)) {
            ++totals.servingEvictions;
            if (table.Insert(key, value) != DeviceImageKeys::Insertion::Full) return;
        }
        noVictim = stamp();
    }
    const auto counts = table.Totals();
    const auto size = std::to_string(counts.entries) + " entries in " + std::to_string(counts.buckets) + " buckets";
    const auto failed = (counts.entries + 1u) * 2u > counts.buckets ? "the bindless key table is full (" + size + ", the load limit is half the buckets) and cannot grow"
                                                                    : "the bindless key table has no bucket for a key (" + size + ", under the load limit): the " + std::to_string(Abi::ProbeSteps) + " buckets from its home bucket hold keys that cannot move out of their own probe windows, and the table cannot grow";
    throw BindlessKeyTableFull("AGC graphics: " + failed + ", and " + (serving.empty() ? std::string("every entry is used by the batch being recorded") : std::string("every other entry is read by the tables being served or was missed by a shader")));
}

void TextureService::place(const DeviceImageKeys::Key& key, BindlessResolution resolution, Recorder& recorder, Lock& lock, std::uint64_t lastUsed) {
    auto entry = entries.extract(entries.try_emplace(key).first);
    decltype(owners) stagedOwners;
    if (resolution.owner != nullptr) stagedOwners.try_emplace(resolution.owner.get());
    decltype(perUseKeys) stagedPerUse;
    if (resolution.perUse) stagedPerUse.insert(key);
    decltype(liveKeys) stagedLive;
    if (resolution.owner != nullptr) stagedLive.insert(key);
    decltype(tableSamplerKeys) stagedTableSampler;
    if (key[Abi::SamplerClassWord] == Heap::TableSamplerClass) stagedTableSampler.insert(key);
    auto value = resolution.value;
    value.slot = acquireImage(resolution.view, resolution.layout, recorder, lock);
    const bool imageFresh = freshImageSlot(resolution.view);
    try {
        value.samplerSlot = acquireSampler(resolution.sampler, recorder, lock);
    } catch (...) {
        auto partial = resolution;
        partial.sampler = VK_NULL_HANDLE;
        partial.owner.reset();
        releaseResolution(partial, recorder, imageFresh);
        throw;
    }
    const bool samplerFresh = freshSamplerSlot(resolution.sampler);
    try {
        insertValue(key, value, recorder);
    } catch (...) {
        auto partial = resolution;
        partial.owner.reset();
        releaseResolution(partial, recorder, imageFresh, samplerFresh);
        throw;
    }
    SurfaceProof* proof = nullptr;
    if (resolution.owner != nullptr) {
        auto& owner = owners.insert(stagedOwners.extract(resolution.owner.get())).position->second;
        if (owner.references++ == 0u) {
            owner.bytes = resolution.bytes;
            pinnedBytes += resolution.bytes;
        }
        proof = &owner.proof;
        weakenProof(proof, resolution.generation);
    }
    entry.mapped() = Entry{value, std::move(resolution), lastUsed, frame};
    entry.mapped().proof = proof;
    entries.insert(std::move(entry));
    retiring.erase(key);
    ++surfaceEpoch;
    if (!stagedPerUse.empty() && perUseKeys.insert(stagedPerUse.extract(stagedPerUse.begin())).inserted) ++perUseEpoch;
    if (!stagedTableSampler.empty()) tableSamplerKeys.insert(stagedTableSampler.extract(stagedTableSampler.begin()));
    if (!stagedLive.empty()) {
        liveKeys.insert(stagedLive.extract(stagedLive.begin()));
        noteLive(key);
    }
}

BindlessResolution TextureService::take(const DeviceImageKeys::Key& key) {
    auto found = entries.find(key);
    Require(found != entries.end(), "the texture service dropped an entry it does not hold");
    auto resolution = std::move(found->second.resolution);
    entries.erase(found);
    permanentRefusals.erase(key);
    tableSamplerKeys.erase(key);
    if (liveKeys.erase(key) != 0u) {
        ++liveSurfaceEpoch;
        ++namedSurfaceEpoch;
    }
    missedKeys.erase(key);
    ++surfaceEpoch;
    if (perUseKeys.erase(key) != 0u) ++perUseEpoch;
    return resolution;
}

void TextureService::install(const DeviceImageKeys::Key& key, BindlessResolution resolution, Recorder& recorder, Lock& lock) {
    if (entries.contains(key)) {
        discard(resolution, recorder);
        return;
    }
    place(key, std::move(resolution), recorder, lock, recorder.OpenSerial());
    ++totals.created;
}

void TextureService::replace(const DeviceImageKeys::Key& key, Recorder& recorder, Lock& lock, const BindlessPrepared* early, bool producerPending) {
    lock.unlock();
    const auto started = std::chrono::steady_clock::now();
    BindlessPrepared prepared;
    bool reused = false;
    if (early != nullptr) {
        prepared = *early;
        reused = resolver->RefreshGeneration(prepared);
    }
    if (!reused) prepared = prepare(key);
    const auto prepareNanoseconds = Elapsed(started);
    BindlessResolution fresh;
    std::string refusal = producerPending ? "a pending render producer has not published the sampled image" : prepared.refusal;
    const bool permanent = prepared.permanent;
    const bool modeRefusal = !producerPending && prepared.modeRefusal.has_value();
    if (refusal.empty() && !modeRefusal) {
        try {
            fresh = settle(prepared);
        } catch (const VulkanCallError& error) {
            if (error.AllocationFailed()) {
                lock.lock();
                throw;
            }
            refusal = error.what();
        } catch (const std::runtime_error& error) {
            refusal = error.what();
            fresh = {};
        }
    }
    const auto commitNanoseconds = Elapsed(started) - prepareNanoseconds;
    lock.lock();
    totals.replacePrepareNanoseconds += prepareNanoseconds;
    totals.replaceCommitNanoseconds += commitNanoseconds;
    if (reused) ++totals.earlyUsed;
    if (!permanent && prepared.mappingSerial != memory->MappingSerial()) mappingSerial = prepared.mappingSerial;
    auto found = entries.find(key);
    if (found == entries.end()) {
        discard(fresh, recorder);
        return;
    }
    if (refusal.empty() && !modeRefusal && fresh.view == found->second.resolution.view && fresh.sampler == found->second.resolution.sampler && fresh.owner == found->second.resolution.owner && fresh.value == found->second.resolution.value) {
        auto& kept = found->second.resolution;
        if (fresh.generation < kept.generation) ++weakenedEpoch;
        weakenProof(found->second.proof, fresh.generation);
        kept.generation = fresh.generation;
        kept.perUse = fresh.perUse;
        kept.dcc = fresh.dcc;
        if (!kept.perUse && perUseKeys.erase(key) != 0u) ++perUseEpoch;
        else if (kept.perUse && perUseKeys.insert(key).second) ++perUseEpoch;
        return;
    }
    decltype(owners) stagedOwners;
    if (fresh.owner != nullptr) stagedOwners.try_emplace(fresh.owner.get());
    decltype(perUseKeys) stagedPerUse;
    if (fresh.perUse) stagedPerUse.insert(key);
    decltype(liveKeys) stagedLive;
    stagedLive.insert(key);
    if (found->second.resolution.owner != nullptr)
        Require(recorder.KeepWithOutstanding(found->second.resolution.owner), "could not retain an outstanding bindless image");
    if (found->second.resolution.samplerOwner != nullptr)
        Require(recorder.KeepWithOutstanding(found->second.resolution.samplerOwner), "could not retain an outstanding bindless sampler");
    const auto lastUsed = found->second.lastUsed;
    found->second.lastUsed = recorder.OpenSerial();
    bool retryProducer = !refusal.empty() && producerPending;
    if (!refusal.empty() && !permanent && !retryProducer) {
        const auto& previous = found->second.resolution;
        if (previous.bytes != 0u) {
            const auto serial = resolver->ProducerSerial();
            BindlessProducerQuery query{&previous, previous.address, previous.address + previous.bytes};
            resolver->ScanProducers(std::span(&query, 1));
            retryProducer = query.pending || resolver->ProducerSerial() != serial;
        }
    }
    if (modeRefusal || !refusal.empty()) {
        fresh = {};
        fresh.value.fault = modeRefusal ? refuseMode(prepared) : refuse(key, refusal, permanent && !retryProducer);
        if (retryProducer) {
            fresh.address = found->second.resolution.address;
            fresh.bytes = found->second.resolution.bytes;
            fresh.state = prepared.state != nullptr ? prepared.state : found->second.resolution.state;
        }
    }
    auto value = fresh.value;
    const auto restoreUse = [&] {
        if (const auto kept = entries.find(key); kept != entries.end()) kept->second.lastUsed = lastUsed;
        ++victimEpoch;
    };
    try {
        value.slot = acquireImage(fresh.view, fresh.layout, recorder, lock);
        found->second.lastUsed = recorder.OpenSerial();
    } catch (const DescriptorHeapExhausted&) {
        restoreUse();
        discard(fresh, recorder);
        deferReplacement(key, recorder);
        return;
    } catch (...) {
        restoreUse();
        discard(fresh, recorder);
        throw;
    }
    const bool imageFresh = freshImageSlot(fresh.view);
    const auto releasePartial = [&] {
        restoreUse();
        auto partial = fresh;
        partial.sampler = VK_NULL_HANDLE;
        partial.owner.reset();
        releaseResolution(partial, recorder, imageFresh);
    };
    try {
        value.samplerSlot = acquireSampler(fresh.sampler, recorder, lock);
        found->second.lastUsed = recorder.OpenSerial();
    } catch (const DescriptorHeapExhausted&) {
        releasePartial();
        deferReplacement(key, recorder);
        return;
    } catch (...) {
        releasePartial();
        throw;
    }
    const bool samplerFresh = freshSamplerSlot(fresh.sampler);
    try {
        insertValue(key, value, recorder);
    } catch (...) {
        restoreUse();
        auto partial = fresh;
        partial.owner.reset();
        releaseResolution(partial, recorder, imageFresh, samplerFresh);
        throw;
    }
    found = entries.find(key);
    Require(found != entries.end(), "the texture service lost the entry being replaced");
    SurfaceProof* proof = nullptr;
    if (fresh.owner != nullptr) {
        auto& owner = owners.insert(stagedOwners.extract(fresh.owner.get())).position->second;
        if (owner.references++ == 0u) {
            owner.bytes = fresh.bytes;
            pinnedBytes += fresh.bytes;
        }
        proof = &owner.proof;
        weakenProof(proof, fresh.generation);
    }
    if (refusal.empty() && !modeRefusal) permanentRefusals.erase(key);
    const bool hadSurface = found->second.HasSurface();
    auto old = std::move(found->second.resolution);
    const bool perUse = fresh.perUse;
    found->second = Entry{value, std::move(fresh), lastUsed, found->second.createdFrame, retryProducer};
    found->second.proof = proof;
    const bool wasRetiring = retiring.erase(key) != 0u;
    const auto& current = found->second;
    if (current.resolution.generation < old.generation) ++weakenedEpoch;
    const bool hasSurface = current.HasSurface();
    if (hadSurface != hasSurface || (hasSurface && (wasRetiring || old.address != current.resolution.address || old.bytes != current.resolution.bytes))) {
        ++liveSurfaceEpoch;
        ++namedSurfaceEpoch;
    }
    ++surfaceEpoch;
    if (found->second.resolution.owner != nullptr || retryProducer) liveKeys.insert(stagedLive.extract(stagedLive.begin()));
    else liveKeys.erase(key);
    if (perUse) {
        if (perUseKeys.insert(stagedPerUse.extract(stagedPerUse.begin())).inserted) ++perUseEpoch;
    } else if (perUseKeys.erase(key) != 0u) {
        ++perUseEpoch;
    }
    releaseResolution(old, recorder);
}

bool TextureService::serveLargestOnDemand(const char* reason) {
    Tracked* largest = nullptr;
    std::size_t largestKeys = 0;
    for (const auto id : serving) {
        auto& tracked = tables.at(id);
        if (tracked.onDemand) continue;
        std::vector<DeviceImageKeys::Key> named;
        for (std::uint32_t record = 0; record < tracked.registration.records; ++record) {
            const auto keys = recordKeys(tracked, record);
            named.insert(named.end(), keys.begin(), keys.end());
        }
        std::sort(named.begin(), named.end());
        const auto count = static_cast<std::size_t>(std::unique(named.begin(), named.end()) - named.begin());
        if (count <= largestKeys) continue;
        largest = &tracked;
        largestKeys = count;
    }
    if (largest == nullptr) return false;
    largest->onDemand = true;
    ++victimEpoch;
    ++totals.onDemandTables;
    std::fprintf(stderr, "[bindless] %s: the largest table of this serve (%u records with %zu uses, %zu keys) is no longer primed, its keys are installed when a shader misses them\n", reason, largest->registration.records, largest->registration.uses.size(), largestKeys);
    return true;
}

void TextureService::commitPrepared(std::vector<BindlessPrepared>& prepared, Recorder& recorder, Lock& lock, bool missed, const Tracked* primed) {
    std::size_t index = 0;
    std::size_t deferred = 0;
    std::list<std::vector<BindlessPrepared>> retried;
    const auto keepRetried = [&] {
        if (!retried.empty() && !retried.front().empty()) missBatches.splice(missBatches.end(), retried);
    };
    try {
        for (; index < prepared.size() && (primed == nullptr || !primed->onDemand); ++index) {
            auto& item = prepared[index];
            if (entries.contains(item.key)) {
                if (missed) missPendingKeys.erase(item.key);
                continue;
            }
            lock.unlock();
            const auto serial = memory->MappingSerial();
            if (!item.permanent && item.mappingSerial != serial) {
                item = prepare(item.key);
            }
            BindlessResolution resolution;
            std::string refusal = item.refusal;
            bool again = false;
            if (refusal.empty() && !item.modeRefusal) {
                try {
                    resolution = settle(item);
                } catch (const VulkanCallError& error) {
                    if (error.AllocationFailed()) again = true;
                    else refusal = error.what();
                } catch (const std::runtime_error& error) {
                    refusal = error.what();
                    resolution = {};
                }
            }
            lock.lock();
            const auto idleFrom = idleSerial(recorder);
            if (again && refusal.empty() && options.deviceRoomSource && fallbackBytes != 0u && pinnedBytes > fallbackBytes && (idleFrom != dropScanIdle || frame != dropScanFrame || pinnedBytes > dropScanBytes)) {
                const auto held = pinnedBytes;
                const auto before = totals.evicted;
                if (idleFrom > options.idleSubmits) evictIdle(recorder, 0u, idleFrom - options.idleSubmits, fallbackBytes, RuntimeSwitches::Set(RuntimeSwitch::BindlessKeepRecent), std::nullopt, fallbackBytes);
                dropScanIdle = idleFrom;
                dropScanFrame = frame;
                dropScanBytes = pinnedBytes;
                ++failedAllocationEvictions;
                if (failedAllocationEvictions <= 5u || (failedAllocationEvictions & (failedAllocationEvictions - 1u)) == 0u) {
                    const auto room = options.deviceRoomSource ? options.deviceRoomSource() : DeviceRoom{};
                    char free[64] = "no memory budget report";
                    if (room.budget != 0u) std::snprintf(free, sizeof(free), "%llu MiB of device memory free", static_cast<unsigned long long>(room.free >> 20u));
                    std::fprintf(stderr, "[bindless] a texture allocation failed with %s: the table dropped %llu idle entries (%.1f of %.1f MiB of textures held) before the texture is tried again (%llu times)\n", free, static_cast<unsigned long long>(totals.evicted - before), static_cast<double>(held - std::min(held, pinnedBytes)) / static_cast<double>(1u << 20u), static_cast<double>(held) / static_cast<double>(1u << 20u), static_cast<unsigned long long>(failedAllocationEvictions));
                }
            }
            bool retryProducer = false;
            if (item.modeRefusal) {
                resolution.value.fault = refuseMode(item);
            } else if (!refusal.empty()) {
                resolution = {};
                const bool permanent = item.permanent && refusal == item.refusal;
                const auto refusalSerial = item.refusal.empty() ? serial : item.mappingSerial;
                again = !permanent && refusalSerial != memory->MappingSerial();
                if (!again) {
                    if (!permanent && item.address != 0u && item.bytes != 0u) {
                        resolution.state = item.state;
                        BindlessProducerQuery query{&resolution, item.address, item.address + item.bytes};
                        const auto scanned = resolver->ProducerSerial();
                        resolver->ScanProducers(std::span(&query, 1));
                        retryProducer = query.pending || resolver->ProducerSerial() != scanned;
                        if (retryProducer) {
                            resolution.address = item.address;
                            resolution.bytes = item.bytes;
                        } else {
                            resolution.state.reset();
                        }
                    }
                    resolution.value.fault = refuse(item.key, refusal, permanent);
                }
            }
            const auto keep = [&] {
                if (deferred != index) prepared[deferred] = std::move(item);
                ++deferred;
            };
            if (again) {
                ++totals.deferredKeys;
                if (missed) keep();
                else if (!missPendingKeys.contains(item.key)) {
                    if (retried.empty()) retried.emplace_back();
                    const auto indexed = missPendingKeys.insert(item.key).first;
                    try {
                        retried.back().push_back(std::move(item));
                    } catch (...) {
                        missPendingKeys.erase(indexed);
                        throw;
                    }
                }
                continue;
            }
            if (!item.permanent && item.mappingSerial != memory->MappingSerial()) mappingSerial = item.mappingSerial;
            const bool lazyRefusal = item.modeRefusal && options.eagerRefusalRecords != std::numeric_limits<std::uint32_t>::max();
            if (missed && !lazyRefusal && missedKeys.insert(item.key).second && liveKeys.contains(item.key)) {
                ++liveSurfaceEpoch;
                ++namedSurfaceEpoch;
            }
            bool unplaced = true;
            while (unplaced && (primed == nullptr || !primed->onDemand)) {
                unplaced = false;
                try {
                    install(item.key, resolution, recorder, lock);
                    if (retryProducer) {
                        auto& queued = entries.at(item.key);
                        if (liveKeys.insert(item.key).second) noteLive(item.key);
                        queued.retryProducer = true;
                        queued.producerPending = true;
                    }
                    if (missed) missPendingKeys.erase(item.key);
                } catch (const BindlessKeyTableFull& error) {
                    if (missed) keep();
                    else if (serveLargestOnDemand(error.what())) unplaced = true;
                    else throw;
                } catch (const DescriptorHeapExhausted&) {
                    if (!missed) throw;
                    keep();
                }
            }
        }
    } catch (...) {
        if (!lock.owns_lock()) lock.lock();
        prepared.erase(prepared.begin() + static_cast<std::ptrdiff_t>(deferred), prepared.begin() + static_cast<std::ptrdiff_t>(index));
        keepRetried();
        throw;
    }
    prepared.erase(prepared.begin() + static_cast<std::ptrdiff_t>(deferred), prepared.begin() + static_cast<std::ptrdiff_t>(index));
    keepRetried();
}

void TextureService::commitTable(Tracked& tracked, Recorder& recorder, Lock& lock, std::size_t limit) {
    const auto started = std::chrono::steady_clock::now();
    while (!tracked.pending.empty() && limit != 0) {
        const auto count = std::min(limit, tracked.pending.size());
        std::vector<BindlessPrepared> batch(std::make_move_iterator(tracked.pending.end() - static_cast<std::ptrdiff_t>(count)), std::make_move_iterator(tracked.pending.end()));
        tracked.pending.resize(tracked.pending.size() - count);
        limit -= count;
        const auto restore = [&] { tracked.pending.insert(tracked.pending.end(), std::make_move_iterator(batch.begin()), std::make_move_iterator(batch.end())); };
        bool postponed = false;
        try {
            commitPrepared(batch, recorder, lock, false, &tracked);
            postponed = tracked.onDemand;
        } catch (const BindlessKeyTableFull&) {
            postponed = true;
        } catch (...) {
            restore();
            tracked.primerNanoseconds += Elapsed(started);
            throw;
        }
        if (postponed) {
            restore();
            totals.postponedKeys += tracked.pending.size();
            tracked.pending.clear();
            tracked.evictionEpoch = ~std::uint64_t{0};
        }
    }
    tracked.primerNanoseconds += Elapsed(started);
    if (!tracked.pending.empty() || tracked.state != TableState::Prepared) return;
    --preparedTables;
    tracked.primedSerial = recorder.OpenSerial();
    tracked.state = TableState::Done;
    ++totals.primed;
    totals.primerNanoseconds += tracked.primerNanoseconds;
    changed.notify_all();
}

void TextureService::prepareServedTable(Tracked& tracked, Lock& lock) {
    if (tracked.state == TableState::Prepared) {
        const auto address = tracked.registration.base;
        const auto bytes = static_cast<std::size_t>(tracked.span);
        lock.unlock();
        try {
            memory->Collect(address, bytes);
            const bool unchanged = memory->Unchanged(address, bytes, tracked.oldest);
            lock.lock();
            if (!unchanged || tracked.readMapping != memory->MappingSerial()) {
                tracked.pending.clear();
                tracked.state = TableState::Queued;
                --preparedTables;
            }
        } catch (...) {
            if (!lock.owns_lock()) lock.lock();
            throw;
        }
    }
    if (tracked.state == TableState::Queued || tracked.state == TableState::Reading) {
        auto job = beginRead(tracked);
        std::erase(queue, tracked.id);
        lock.unlock();
        try {
            static_cast<void>(readTable(job));
        } catch (...) {
            lock.lock();
            if (failRead(job) && options.worker) {
                queue.push_back(job.id);
                changed.notify_all();
            }
            throw;
        }
        lock.lock();
    }
}

void TextureService::redecode(Tracked& tracked, Lock& lock) {
    const auto& registration = tracked.registration;
    if (tracked.unmapped || tracked.pageGenerations.empty()) return;
    lock.unlock();
    memory->Collect(registration.base, static_cast<std::size_t>(tracked.span));
    const bool unchanged = memory->Unchanged(registration.base, static_cast<std::size_t>(tracked.span), tracked.oldest);
    if (unchanged) {
        lock.lock();
        return;
    }
    const auto end = registration.base + tracked.span;
    std::vector<std::pair<std::uint32_t, std::array<std::uint32_t, Abi::DescriptorWords>>> rewritten;
    std::vector<std::uint64_t> generations = tracked.pageGenerations;
    std::vector<bool> changedPages(generations.size(), false);
    std::uint64_t pagesChanged = 0;
    std::uint64_t recordsRead = 0;
    for (std::size_t page = 0; page < generations.size(); ++page) {
        const auto first = std::max(registration.base, tracked.firstPage + page * PageBytes);
        const auto last = std::min(end, tracked.firstPage + (page + 1u) * PageBytes);
        if (first >= last || memory->Unchanged(first, static_cast<std::size_t>(last - first), generations[page])) continue;
        ++pagesChanged;
        generations[page] = memory->Collect(first, static_cast<std::size_t>(last - first));
        changedPages[page] = true;
    }
    const auto recordBytes = registration.dwords * 4u;
    const bool blockReads = registration.stride >= recordBytes && registration.stride % 4u == 0u && registration.stride != 0u;
    std::vector<std::uint32_t> block;
    std::uint32_t nextRecord = 0;
    for (std::size_t page = 0; page < generations.size(); ++page) {
        if (!changedPages[page]) continue;
        const auto first = std::max(registration.base, tracked.firstPage + page * PageBytes);
        const auto last = std::min(end, tracked.firstPage + (page + 1u) * PageBytes);
        const auto firstRecord = static_cast<std::uint32_t>(first - registration.base < recordBytes ? 0u : (first - registration.base - recordBytes) / registration.stride + 1u);
        const auto start = std::max(nextRecord, firstRecord);
        const auto stop = blockReads ? std::min<std::uint64_t>(registration.records, (last - registration.base + registration.stride - 1u) / registration.stride) : 0u;
        bool read = false;
        if (start < stop) {
            block.resize(static_cast<std::size_t>(((stop - start - 1u) * registration.stride + recordBytes) / 4u));
            read = memory->Read(registration.base + static_cast<std::uint64_t>(start) * registration.stride, block);
        }
        for (auto record = start; record < registration.records; ++record) {
            const auto address = registration.base + static_cast<std::uint64_t>(record) * registration.stride;
            if (address >= last) break;
            nextRecord = record + 1u;
            if (address + recordBytes <= first) continue;
            const auto held = tracked.words.begin() + static_cast<std::ptrdiff_t>(record) * Abi::DescriptorWords;
            std::array<std::uint32_t, Abi::DescriptorWords> words{};
            ++recordsRead;
            if (read) {
                const auto current = block.begin() + static_cast<std::ptrdiff_t>(static_cast<std::size_t>(record - start) * (registration.stride / 4u));
                if (std::equal(current, current + registration.dwords, held)) continue;
                std::copy_n(current, registration.dwords, words.begin());
            } else if (!memory->Read(address, std::span<std::uint32_t>(words).first(registration.dwords))) std::fill(words.begin(), words.end(), 0u);
            if (std::equal(words.begin(), words.end(), held)) continue;
            rewritten.emplace_back(record, words);
        }
    }
    lock.lock();
    tracked.pageGenerations = std::move(generations);
    tracked.oldest = *std::min_element(tracked.pageGenerations.begin(), tracked.pageGenerations.end());
    totals.pagesChanged += pagesChanged;
    totals.recordsRead += recordsRead;
    if (!rewritten.empty()) {
        tracked.perUseEpoch = ~std::uint64_t{0};
        tracked.surfaceEpoch = ~std::uint64_t{0};
        ++tracked.bindTicket;
        if (tracked.bound && tracked.rewritten.size() + rewritten.size() <= registration.records) {
            for (const auto& [record, words] : rewritten) tracked.rewritten.push_back(record);
        } else {
            tracked.bound = false;
            tracked.rewritten.clear();
            tracked.evictionEpoch = ~std::uint64_t{0};
        }
        ++victimEpoch;
    }
    for (const auto& [record, words] : rewritten) {
        std::copy(words.begin(), words.end(), tracked.words.begin() + static_cast<std::ptrdiff_t>(record) * Abi::DescriptorWords);
        ++totals.recordsChanged;
    }
}

void TextureService::noteLive(const DeviceImageKeys::Key& key) {
    ++liveSurfaceEpoch;
    if (missedKeys.contains(key)) ++namedSurfaceEpoch;
    if (missPendingKeys.contains(key)) ++evictionEpoch;
}

bool TextureService::refusedMode(const DeviceImageKeys::Key& key) const {
    if (refusedModes.empty()) return false;
    const auto tag = ModeRefusalTag(key);
    return refusedModes[(tag >> 1u) % RefusedModeSlots] == tag;
}

void TextureService::dropModeRefusals(std::vector<BindlessPrepared>& prepared) {
    std::erase_if(prepared, [&](const BindlessPrepared& item) {
        if (!item.modeRefusal) return false;
        if (refusedModes.empty()) refusedModes.resize(RefusedModeSlots);
        const auto tag = ModeRefusalTag(item.key);
        refusedModes[(tag >> 1u) % RefusedModeSlots] = tag;
        ++totals.unstoredRefusals;
        return true;
    });
}

bool TextureService::namesCurrent(const Tracked& tracked) const {
    return tracked.bound && !tracked.tableSampled && tracked.rewritten.empty() && tracked.evictionEpoch == evictionEpoch;
}

bool TextureService::needsBinding(const Tracked& tracked) const {
    if (tracked.evictionEpoch != evictionEpoch || !tracked.rewritten.empty()) return true;
    return !tracked.bound && !options.wholeTableWalks && !tracked.onDemand && !tracked.words.empty();
}

void TextureService::reverify(Tracked& tracked, Recorder& recorder, Lock& lock) {
    const auto targetEpoch = evictionEpoch;
    const auto ticket = ++tracked.bindTicket;
    auto rewritten = std::exchange(tracked.rewritten, {});
    const bool partial = std::exchange(tracked.bound, false) && tracked.evictionEpoch == targetEpoch;
    if (tracked.onDemand) {
        tracked.named.clear();
        tracked.evictionEpoch = targetEpoch;
        return;
    }
    const std::uint64_t width = tracked.registration.uses.size();
    const bool lazyRefusals = tracked.registration.records > options.eagerRefusalRecords;
    struct NamedPart {
        std::vector<NamedEntry> fresh;
        std::vector<std::pair<std::uint64_t, DeviceImageKeys::Key>> absent;
    };
    const auto name = [](std::vector<NamedEntry>& names, std::uint64_t position, KeyedEntry& found) {
        if (found.second.Live()) names.push_back({position, &found});
    };
    const auto visit = [&](NamedPart& part, std::uint32_t record) {
        auto next = record * width;
        for (const auto& key : ProjectRecordKeys(tracked.words, tracked.registration.uses, record)) {
            const auto position = next++;
            if (lazyRefusals && refusedMode(key)) continue;
            if (const auto found = entries.find(key); found != entries.end()) name(part.fresh, position, *found);
            else if (!missPendingKeys.contains(key)) part.absent.emplace_back(position, key);
        }
    };
    if (partial && std::ranges::adjacent_find(rewritten, std::ranges::greater_equal{}) != rewritten.end()) {
        std::sort(rewritten.begin(), rewritten.end());
        rewritten.erase(std::unique(rewritten.begin(), rewritten.end()), rewritten.end());
    }
    const std::size_t count = partial ? rewritten.size() : tracked.registration.records;
    std::vector<NamedPart> parts(PartsOf(count, options.recordsPerPart));
    VisitParts(count, parts.size(), [&](std::size_t part, std::size_t first, std::size_t last) {
        NamedPart mine;
        for (auto index = first; index < last; ++index) visit(mine, partial ? rewritten[index] : static_cast<std::uint32_t>(index));
        parts[part] = std::move(mine);
    });
    auto& [fresh, absent] = parts.front();
    for (const auto& part : std::span(parts).subspan(1u)) {
        fresh.insert(fresh.end(), part.fresh.begin(), part.fresh.end());
        absent.insert(absent.end(), part.absent.begin(), part.absent.end());
    }
    totals.splitWalks += parts.size() > 1u ? 1u : 0u;
    if (partial) totals.boundRecords += count;
    else ++totals.boundTables;
    if (!absent.empty()) {
        std::set<DeviceImageKeys::Key> wanted;
        for (const auto& [position, key] : absent) wanted.insert(key);
        lock.unlock();
        auto prepared = prepareKeys(std::vector<DeviceImageKeys::Key>(wanted.begin(), wanted.end()));
        lock.lock();
        if (lazyRefusals) dropModeRefusals(prepared);
        commitPrepared(prepared, recorder, lock, false, &tracked);
        if (tracked.bindTicket != ticket || evictionEpoch != targetEpoch || tracked.onDemand) {
            tracked.evictionEpoch = targetEpoch;
            return;
        }
        for (const auto& [position, key] : absent) {
            if (const auto found = entries.find(key); found != entries.end()) name(fresh, position, *found);
        }
        std::ranges::sort(fresh, {}, &NamedEntry::position);
    }
    tracked.evictionEpoch = targetEpoch;
    if (options.wholeTableWalks || tracked.words.empty()) return;
    if (partial) {
        std::vector<NamedEntry> kept;
        std::vector<NamedEntry> dropped;
        auto record = rewritten.begin();
        for (const auto& item : tracked.named) {
            while (record != rewritten.end() && (*record + std::uint64_t{1}) * width <= item.position) ++record;
            (record != rewritten.end() && *record * width <= item.position ? dropped : kept).push_back(item);
        }
        if (dropped != fresh) {
            tracked.named.clear();
            std::ranges::merge(kept, fresh, std::back_inserter(tracked.named), {}, &NamedEntry::position, &NamedEntry::position);
            tracked.namedSurfaceEpoch = ~std::uint64_t{0};
        }
    } else {
        tracked.named = std::move(fresh);
        tracked.namedSurfaceEpoch = ~std::uint64_t{0};
    }
    tracked.bound = true;
}

void TextureService::scanProducers(std::span<Entry* const> scanned) {
    std::vector<BindlessProducerQuery> queries;
    std::vector<Entry*> selected;
    for (auto* entry : scanned) {
        if (entry == nullptr) continue;
        const auto& resolution = entry->resolution;
        if (resolution.bytes == 0u) continue;
        queries.push_back({&resolution, resolution.address, resolution.address + resolution.bytes});
        selected.push_back(entry);
    }
    if (queries.empty()) return;
    resolver->ScanProducers(queries);
    for (std::size_t index = 0; index < selected.size(); ++index) selected[index]->producerPending = queries[index].pending;
}

bool TextureService::pendingNow(const DeviceImageKeys::Key& key, bool pending) {
    if (!pending) return false;
    const auto found = entries.find(key);
    if (found == entries.end()) return false;
    const std::array<Entry*, 1> rescanned{&found->second};
    scanProducers(rescanned);
    return found->second.producerPending;
}

void TextureService::listSurfaces(Tracked& tracked) {
    const bool named = namesCurrent(tracked);
    if (tracked.surfaceEpoch == liveSurfaceEpoch || (named && tracked.namedSurfaceEpoch == namedSurfaceEpoch)) return;
    const auto list = std::make_shared<SurfaceList>();
    ++listPass;
    const auto addEntry = [&](KeyedEntry& found) {
        auto& [key, entry] = found;
        if (!entry.HasSurface() || std::exchange(entry.listed, listPass) == listPass) return;
        list->keys.push_back(key);
        list->entries.push_back(&entry);
    };
    const auto addSurface = [&](const DeviceImageKeys::Key& key) {
        if (const auto found = entries.find(key); found != entries.end()) addEntry(*found);
    };
    if (named) {
        for (const auto& item : tracked.named) addEntry(*item.entry);
    } else {
        std::set<DeviceImageKeys::Key> images;
        for (std::uint32_t record = 0; record < tracked.registration.records; ++record) {
            for (auto key : recordKeys(tracked, record)) {
                if (key[Abi::SamplerClassWord] != Heap::TableSamplerClass) {
                    addSurface(key);
                    continue;
                }
                std::fill_n(key.begin() + Abi::SamplerWord, Abi::SamplerWords, 0u);
                if (!images.insert(key).second) continue;
                for (auto found = tableSamplerKeys.lower_bound(key); found != tableSamplerKeys.end() && std::equal(key.begin(), key.begin() + Abi::SamplerWord, found->begin()); ++found) addSurface(*found);
            }
        }
    }
    tracked.projectedSurfaces = list->keys.size();
    for (const auto& key : missedKeys) {
        if (std::ranges::any_of(tracked.registration.uses, [&](const BindlessUse& use) { return KeyMatchesUse(key, use); })) addSurface(key);
    }
    auto& order = list->order;
    order.resize(list->entries.size());
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::ranges::sort(order, {}, [&](std::size_t index) { return list->entries[index]->resolution.address; });
    for (std::size_t position = 0; position < order.size(); ++position) {
        const auto& resolution = list->entries[order[position]]->resolution;
        const auto end = resolution.address + resolution.bytes;
        if (!list->ranges.empty() && resolution.address <= list->ranges.back().second) {
            list->ranges.back().second = std::max(list->ranges.back().second, end);
            continue;
        }
        list->ranges.emplace_back(resolution.address, end);
        list->firsts.push_back(position);
    }
    list->firsts.push_back(order.size());
    totals.surfacesListed += list->keys.size();
    tracked.proofs.assign(list->ranges.size(), 0u);
    tracked.surfaceList = list;
    tracked.perUseEpoch = ~std::uint64_t{0};
    tracked.surfaceEpoch = liveSurfaceEpoch;
    tracked.namedSurfaceEpoch = named ? namedSurfaceEpoch : ~std::uint64_t{0};
    ++totals.surfaceRebuilds;
}

void TextureService::weakenProof(SurfaceProof* proof, std::uint64_t generation) {
    if (proof != nullptr && generation < proof->generation) proof->generation = 0u;
}

std::uint64_t TextureService::sharedProof(std::span<Entry* const> located, std::span<const std::size_t> surfaces, std::uint64_t released, std::uint64_t mapping) const {
    auto oldest = std::numeric_limits<std::uint64_t>::max();
    for (const auto index : surfaces) {
        const auto* entry = located[index];
        if (entry == nullptr || entry->proof == nullptr || entry->retryProducer) return 0u;
        const auto& resolution = entry->resolution;
        auto& proof = *entry->proof;
        if (proof.generation == 0u || proof.mapping != mapping) return 0u;
        if (resolution.address < proof.address || resolution.address + resolution.bytes > proof.address + proof.bytes) return 0u;
        if (proof.released != released) {
            if (!resolver->Current(resolution)) return 0u;
            proof.released = released;
        }
        oldest = std::min(oldest, proof.generation);
    }
    return oldest;
}

void TextureService::markServe(ServeStage stage) {
    const auto now = std::chrono::steady_clock::now();
    serveStages[static_cast<std::size_t>(stage)] += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - serveMark).count());
    serveMark = now;
}

void TextureService::revalidateServed(Tracked& tracked, Recorder& recorder, Lock& lock) {
    listSurfaces(tracked);
    const auto list = tracked.surfaceList;
    if (list == nullptr || list->keys.empty()) return;
    const auto& keys = list->keys;
    const auto& ranges = list->ranges;
    const auto liveEpoch = liveSurfaceEpoch;
    const auto generation = options.wholeSurfaceChecks ? 0u : memory->WriteGeneration();
    const auto released = generation != 0u ? resolver->ReleaseEpoch() : std::nullopt;
    const ProofEpochs epochs{weakenedEpoch, released.value_or(0u), memory->MappingSerial()};
    if (!released.has_value() || tracked.proofEpochs != epochs) {
        std::ranges::fill(tracked.proofs, 0u);
        tracked.proofEpochs = epochs;
    }
    const bool sharing = released.has_value() && !options.tableProofsOnly;
    for (std::size_t range = 0; sharing && range < ranges.size(); ++range) {
        if (tracked.proofs[range] != 0u) continue;
        tracked.proofs[range] = sharedProof(list->entries, list->SurfacesOf(range), *released, epochs.mapping);
        if (tracked.proofs[range] != 0u) ++totals.adoptedRanges;
    }
    markServe(ServeStage::List);
    const auto steady = [&] { return tracked.surfaceList == list && liveSurfaceEpoch == liveEpoch; };
    auto locatedLiveEpoch = liveEpoch;
    auto locatedEntryEpoch = surfaceEpoch;
    std::vector<Entry*> relocated;
    std::span<Entry* const> located = list->entries;
    const auto relock = [&] {
        lock.lock();
        if (locatedLiveEpoch == liveSurfaceEpoch && (relocated.empty() || locatedEntryEpoch == surfaceEpoch)) return;
        relocated.resize(keys.size());
        for (std::size_t index = 0; index < keys.size(); ++index) {
            const auto found = entries.find(keys[index]);
            relocated[index] = found == entries.end() ? nullptr : &found->second;
        }
        locatedLiveEpoch = liveSurfaceEpoch;
        locatedEntryEpoch = surfaceEpoch;
        located = relocated;
        ++totals.surfaceLookups;
    };
    std::vector<std::pair<std::uint64_t, std::uint64_t>> uncollected;
    std::vector<std::uint8_t> collected(ranges.size());
    lock.unlock();
    for (std::size_t index = 0; index < ranges.size(); ++index) {
        const auto [begin, end] = ranges[index];
        collected[index] = memory->Collect(begin, static_cast<std::size_t>(end - begin)) != 0u;
        if (!collected[index]) uncollected.emplace_back(begin, end);
    }
    relock();
    markServe(ServeStage::Collect);
    std::vector<std::size_t> proved;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> provedRanges;
    const bool settled = steady();
    for (std::size_t index = 0; index < ranges.size(); ++index) {
        if (!collected[index]) {
            ++totals.openedUncollected;
            continue;
        }
        if (!settled || tracked.proofs[index] == 0u) {
            ++totals.openedUnproved;
            continue;
        }
        proved.push_back(index);
        provedRanges.push_back(ranges[index]);
    }
    std::vector<std::uint8_t> holds(ranges.size());
    if (!proved.empty()) {
        const auto pending = std::make_unique<bool[]>(proved.size());
        resolver->ScanProducerRanges(provedRanges, std::span<bool>(pending.get(), proved.size()));
        for (std::size_t index = 0; index < proved.size(); ++index) {
            if (pending[index]) {
                ++totals.openedPending;
                continue;
            }
            const auto range = proved[index];
            const auto [begin, end] = provedRanges[index];
            holds[range] = memory->Unchanged(begin, static_cast<std::size_t>(end - begin), tracked.proofs[range]);
            if (!holds[range] && sharing) {
                const auto proof = sharedProof(located, list->SurfacesOf(range), *released, epochs.mapping);
                holds[range] = proof > tracked.proofs[range] && memory->Unchanged(begin, static_cast<std::size_t>(end - begin), proof);
                if (holds[range]) {
                    tracked.proofs[range] = proof;
                    ++totals.adoptedRanges;
                }
            }
            if (!holds[range]) ++totals.openedWritten;
        }
    }
    std::vector<std::size_t> opened;
    for (std::size_t index = 0; index < ranges.size(); ++index) {
        if (!holds[index]) opened.push_back(index);
    }
    markServe(ServeStage::Prove);
    totals.provedRanges += ranges.size() - opened.size();
    totals.checkedRanges += opened.size();
    if (opened.empty()) return;
    if (!uncollected.empty()) {
        std::set<std::pair<std::uint64_t, std::uint64_t>> exact;
        for (const auto range : opened) {
            if (collected[range]) continue;
            for (const auto index : list->SurfacesOf(range)) {
                if (located[index] == nullptr || located[index]->resolution.bytes == 0u) continue;
                const auto& resolution = located[index]->resolution;
                exact.emplace(resolution.address, resolution.address + resolution.bytes);
            }
        }
        uncollected.clear();
        lock.unlock();
        for (const auto& [begin, end] : exact) {
            if (memory->Collect(begin, static_cast<std::size_t>(end - begin)) == 0u) uncollected.emplace_back(begin, end);
        }
        relock();
    }
    std::vector<Entry*> scanned;
    for (const auto range : opened) {
        for (const auto index : list->SurfacesOf(range)) scanned.push_back(located[index]);
    }
    scanProducers(scanned);
    std::vector<std::pair<DeviceImageKeys::Key, bool>> stale;
    for (const auto range : opened) {
        bool clean = collected[range] != 0u && released.has_value() && steady();
        for (const auto index : list->SurfacesOf(range)) {
            const auto* entry = located[index];
            if (entry == nullptr) {
                clean = false;
                continue;
            }
            const auto& resolution = entry->resolution;
            if (entry->retryProducer) {
                clean = false;
                if (!entry->producerPending) stale.emplace_back(keys[index], false);
                continue;
            }
            if (resolution.owner == nullptr || resolution.bytes == 0u) {
                clean = false;
                continue;
            }
            ++totals.servedChecked;
            const bool reached = !std::ranges::binary_search(uncollected, std::pair{resolution.address, resolution.address + resolution.bytes});
            if (!entry->producerPending && reached && memory->Unchanged(resolution.address, static_cast<std::size_t>(resolution.bytes), resolution.generation) && resolver->Current(resolution)) {
                if (entry->proof != nullptr && collected[range] != 0u && released.has_value()) *entry->proof = {resolution.address, resolution.bytes, generation, epochs.mapping, *released};
                continue;
            }
            clean = false;
            stale.emplace_back(keys[index], entry->producerPending);
        }
        if (tracked.surfaceList == list) tracked.proofs[range] = clean ? generation : 0u;
    }
    markServe(ServeStage::Check);
    for (const auto& [key, pending] : stale) {
        if (!entries.contains(key)) continue;
        ++totals.servedStale;
        replace(key, recorder, lock, nullptr, pendingNow(key, pending));
    }
    markServe(ServeStage::Replace);
}

void TextureService::stageMisses(Lock& lock) {
    changed.wait(lock, [&] { return !takingMisses; });
    takingMisses = true;
    try {
        if (unpreparedMisses.empty()) {
            lock.unlock();
            auto misses = table.TakeMisses();
            lock.lock();
            unpreparedMisses = std::move(misses);
        }
        decltype(missPendingKeys) keys;
        std::vector<DeviceImageKeys::Key> fresh;
        fresh.reserve(unpreparedMisses.size());
        for (const auto& miss : unpreparedMisses) {
            if (!entries.contains(miss.key) && !missPendingKeys.contains(miss.key) && keys.insert(miss.key).second) fresh.push_back(miss.key);
        }
        lock.unlock();
        std::vector<BindlessPrepared> prepared;
        prepared.reserve(fresh.size());
        for (const auto& key : fresh) prepared.push_back(prepare(key));
        lock.lock();
        if (!prepared.empty()) missBatches.emplace_back(std::move(prepared));
        missPendingKeys.merge(keys);
        totals.misses += unpreparedMisses.size();
        unpreparedMisses.clear();
    } catch (...) {
        if (!lock.owns_lock()) lock.lock();
        takingMisses = false;
        changed.notify_all();
        throw;
    }
    takingMisses = false;
    changed.notify_all();
}

void TextureService::resolveMisses(Recorder& recorder, Lock& lock) {
    stageMisses(lock);
    commitMisses(recorder, lock, false);
}

void TextureService::commitMisses(Recorder& recorder, Lock& lock, bool background) {
    const bool serve = serveSerial != 0u;
    if (!serve) serveSerial = recorder.OpenSerial();
    const auto finish = [&] {
        if (serve) return;
        serveSerial = 0u;
        ++victimEpoch;
    };
    const auto count = missBatches.size();
    auto batch = missBatches.begin();
    for (std::size_t index = 0; index < count; ++index) {
        const auto before = batch->size();
        const auto account = [&] {
            const auto done = before - batch->size();
            totals.missesResolved += done;
            if (background) totals.workerCommitted += done;
        };
        try {
            commitPrepared(*batch, recorder, lock, true);
        } catch (...) {
            account();
            finish();
            throw;
        }
        account();
        if (batch->empty()) batch = missBatches.erase(batch);
        else ++batch;
    }
    finish();
}

void TextureService::refreshPerUse(std::span<const std::uint64_t> served, Recorder& recorder, Lock& lock) {
    if (perUseKeys.empty()) return;
    std::set<DeviceImageKeys::Key> keys;
    if (served.empty()) {
        keys = perUseKeys;
    } else {
        for (const auto id : served) {
            auto found = tables.find(id);
            if (found == tables.end()) continue;
            auto& tracked = found->second;
            if (options.lazy || tracked.words.empty()) {
                for (const auto& key : perUseKeys) {
                    if (std::any_of(tracked.registration.uses.begin(), tracked.registration.uses.end(), [&](const BindlessUse& use) { return KeyMatchesUse(key, use); })) keys.insert(key);
                }
                continue;
            }
            if (namesCurrent(tracked)) {
                listSurfaces(tracked);
                if (tracked.perUseEpoch != perUseEpoch) {
                    tracked.perUse.clear();
                    for (std::size_t index = 0; index < tracked.projectedSurfaces; ++index) {
                        if (tracked.surfaceList->entries[index]->resolution.perUse) tracked.perUse.push_back(tracked.surfaceList->keys[index]);
                    }
                    tracked.perUseEpoch = perUseEpoch;
                }
                keys.insert(tracked.perUse.begin(), tracked.perUse.end());
                continue;
            }
            if (tracked.perUseEpoch != perUseEpoch) {
                static_assert(Abi::SamplerWord + Abi::SamplerWords == Abi::KeyWords);
                tracked.perUse.clear();
                std::set<DeviceImageKeys::Key> selected;
                std::set<DeviceImageKeys::Key> imageUses;
                for (std::uint32_t record = 0; record < tracked.registration.records; ++record) {
                    for (auto key : recordKeys(tracked, record)) {
                        if (key[Abi::SamplerClassWord] != Heap::TableSamplerClass) {
                            if (perUseKeys.contains(key) && selected.insert(key).second) tracked.perUse.push_back(key);
                            continue;
                        }
                        std::fill_n(key.begin() + Abi::SamplerWord, Abi::SamplerWords, 0u);
                        if (!imageUses.insert(key).second) continue;
                        for (auto found = perUseKeys.lower_bound(key); found != perUseKeys.end() && std::equal(key.begin(), key.begin() + Abi::SamplerWord, found->begin()); ++found) {
                            if (selected.insert(*found).second) tracked.perUse.push_back(*found);
                        }
                    }
                }
                tracked.perUseEpoch = perUseEpoch;
            }
            keys.insert(tracked.perUse.begin(), tracked.perUse.end());
        }
    }
    for (const auto& key : keys) {
        const auto found = entries.find(key);
        if (found == entries.end() || !found->second.resolution.perUse) continue;
        ++totals.refreshed;
        if (found->second.resolution.dcc) ++totals.dccRefreshed;
        replace(key, recorder, lock);
    }
}

std::uint64_t TextureService::currentBudget() {
    if (options.budgetSource) {
        if (const auto live = options.budgetSource(); live != 0) fallbackBytes = live;
    }
    budgetBytes = fallbackBytes;
    if (!options.deviceRoomSource) return budgetBytes;
    const auto room = options.deviceRoomSource();
    if (room.budget == 0u) return budgetBytes;
    const auto low = std::min(std::max(LowFreeFloor, room.budget / 10u), room.budget / 4u);
    const auto high = std::min(std::max(HighFreeFloor, low + low / 2u), room.budget / 2u);
    if (roomShort != (room.free < (roomShort ? high : low))) {
        roomShort = !roomShort;
        if (roomShort) ++roomShortStarts;
        if (roomShortStarts <= 5u || (roomShortStarts & (roomShortStarts - 1u)) == 0u) {
            if (roomShort)
                std::fprintf(stderr, "[bindless] free device memory %llu MiB of a %llu MiB budget is below %llu MiB: the table keeps at most %.1f MiB of textures until more than %llu MiB is free (%.1f MiB held, %llu times)\n", static_cast<unsigned long long>(room.free >> 20u), static_cast<unsigned long long>(room.budget >> 20u), static_cast<unsigned long long>(low >> 20u), static_cast<double>(fallbackBytes) / static_cast<double>(1u << 20u), static_cast<unsigned long long>(high >> 20u), static_cast<double>(pinnedBytes) / static_cast<double>(1u << 20u), static_cast<unsigned long long>(roomShortStarts));
            else
                std::fprintf(stderr, "[bindless] free device memory %llu MiB is above %llu MiB: the table keeps idle entries past %.1f MiB of textures again (%.1f MiB held)\n", static_cast<unsigned long long>(room.free >> 20u), static_cast<unsigned long long>(high >> 20u), static_cast<double>(fallbackBytes) / static_cast<double>(1u << 20u), static_cast<double>(pinnedBytes) / static_cast<double>(1u << 20u));
        }
    }
    if (!roomShort) budgetBytes = std::max(fallbackBytes, pinnedBytes + room.free - std::min(room.free, low));
    return budgetBytes;
}

void TextureService::evictOverBudget(Recorder& recorder, std::uint64_t idleBefore, std::uint64_t budget) {
    if (budget == 0u || pinnedBytes <= budget) {
        budgetScansShort = 0;
        return;
    }
    if (presentSerials.size() > options.idlePresents) idleBefore = std::min(idleBefore, presentSerials.front());
    if (idleBefore == 0u) return;
    const auto slack = budget / 16u;
    const auto wait = budgetScansShort < 2u ? std::uint64_t{0} : std::uint64_t{1} << std::min(3u * (budgetScansShort - 2u), 9u);
    if (frame < budgetScanFrame + wait && budget + slack >= budgetScanBudget && pinnedBytes <= budgetScanBytes + slack) return;
    ++totals.budgetScans;
    evictIdle(recorder, 0u, idleBefore, budget / 4u * 3u, RuntimeSwitches::Set(RuntimeSwitch::BindlessKeepRecent));
    budgetScansShort = pinnedBytes > budget ? budgetScansShort + 1u : 0u;
    budgetScanFrame = frame;
    budgetScanBytes = pinnedBytes;
    budgetScanBudget = budget;
}

bool TextureService::evictIdle(Recorder& recorder, std::size_t wanted, std::uint64_t idleBefore, std::uint64_t targetBytes, bool keepRecent, std::optional<DescriptorHeap::Array> slots, std::uint64_t floorBytes) {
    std::set<DeviceImageKeys::Key> protectedKeys;
    std::set<DeviceImageKeys::Key> protectedImages;
    std::set<BindlessUse> servedUses;
    std::set<BindlessUse> lazyUses;
    const auto imageOf = [](DeviceImageKeys::Key key) {
        std::fill_n(key.begin() + Abi::SamplerWord, Abi::SamplerWords, 0u);
        return key;
    };
    for (const auto& [id, tracked] : tables) {
        if (tracked.lastUsed < idleBefore) continue;
        if (!missedKeys.empty()) servedUses.insert(tracked.registration.uses.begin(), tracked.registration.uses.end());
        if (targetBytes != 0u && (options.lazy || tracked.words.empty())) lazyUses.insert(tracked.registration.uses.begin(), tracked.registration.uses.end());
        for (std::uint32_t record = 0; record < tracked.registration.records; ++record) {
            for (const auto& key : recordKeys(tracked, record)) {
                protectedKeys.insert(key);
                if (key[Abi::SamplerClassWord] == Heap::TableSamplerClass) protectedImages.insert(imageOf(key));
            }
        }
    }
    struct Idle {
        bool reachable;
        std::uint64_t used;
        DeviceImageKeys::Key key;
        auto operator<=>(const Idle& other) const = default;
    };
    std::vector<Idle> idle;
    for (const auto& [key, entry] : entries) {
        if (entry.lastUsed >= idleBefore || protectedKeys.contains(key) || retiring.contains(key)) continue;
        if (key[Abi::SamplerClassWord] == Heap::TableSamplerClass && protectedImages.contains(imageOf(key))) continue;
        if (std::ranges::any_of(lazyUses, [&](const BindlessUse& use) { return KeyMatchesUse(key, use); })) continue;
        if (keepRecent && frame - entry.createdFrame < options.keepPresents) {
            ++totals.keptRecent;
            continue;
        }
        const bool reachable = missedKeys.contains(key) && std::ranges::any_of(servedUses, [&](const BindlessUse& use) { return KeyMatchesUse(key, use); });
        idle.push_back({reachable, entry.lastUsed, key});
    }
    std::sort(idle.begin(), idle.end());
    if (slots.has_value()) {
        const bool images = *slots == DescriptorHeap::Array::SampledImages;
        const auto handleOf = [&](const BindlessResolution& resolution) { return images ? reinterpret_cast<std::uint64_t>(resolution.view) : reinterpret_cast<std::uint64_t>(resolution.sampler); };
        const auto wantedSlots = std::max<std::size_t>(1u, (images ? imageSlots.size() : samplerSlots.size()) / 4u);
        std::map<std::uint64_t, std::uint32_t> dropping;
        std::set<std::uint64_t> freed;
        for (const auto& item : idle) {
            if (freed.size() >= wantedSlots || (item.reachable && !freed.empty())) break;
            const auto& resolution = entries.at(item.key).resolution;
            const auto handle = handleOf(resolution);
            if (handle == 0u) continue;
            const auto references = images ? imageSlots.at(resolution.view).references : samplerSlots.at(resolution.sampler).references;
            if (++dropping[handle] == references) freed.insert(handle);
        }
        if (freed.empty()) return false;
        std::set<DeviceImageKeys::Key> staged;
        for (const auto& item : idle) {
            if (freed.contains(handleOf(entries.at(item.key).resolution))) staged.insert(item.key);
        }
        commitEviction(staged, recorder);
        return true;
    }
    std::set<const void*> releasable;
    if (targetBytes != 0u) {
        wanted = 0;
        std::uint64_t projected = pinnedBytes;
        std::map<const void*, std::uint32_t> dropping;
        for (const auto& [reachable, used, key] : idle) {
            if (projected <= targetBytes || (floorBytes != 0u && reachable && !releasable.empty())) break;
            const auto* owner = entries.at(key).resolution.owner.get();
            const auto found = owners.find(owner);
            if (found == owners.end() || found->second.bytes == 0u || ++dropping[owner] != found->second.references) continue;
            if (projected - std::min(projected, found->second.bytes) < floorBytes) continue;
            projected -= std::min(projected, found->second.bytes);
            releasable.insert(owner);
            wanted += found->second.references;
        }
    }
    std::set<DeviceImageKeys::Key> staged;
    for (const auto& [reachable, used, key] : idle) {
        if (staged.size() >= wanted) break;
        if (targetBytes != 0u && !releasable.contains(entries.at(key).resolution.owner.get())) continue;
        staged.insert(key);
    }
    if (staged.empty()) return false;
    commitEviction(staged, recorder);
    return true;
}

void TextureService::deferReplacement(const DeviceImageKeys::Key& key, Recorder& recorder) {
    ++totals.deferredKeys;
    retiring.insert(key);
    retireNow(recorder);
}

bool TextureService::evictUnserved(Recorder& recorder, std::size_t wanted) {
    const auto idleBefore = idleSerial(recorder);
    std::set<DeviceImageKeys::Key> kept;
    std::set<DeviceImageKeys::Key> demanded;
    std::set<DeviceImageKeys::Key> named;
    for (const auto& [id, tracked] : tables) {
        const bool served = std::find(serving.begin(), serving.end(), id) != serving.end();
        auto& into = !served ? named : tracked.onDemand ? demanded : kept;
        for (std::uint32_t record = 0; record < tracked.registration.records; ++record) {
            for (const auto& key : recordKeys(tracked, record)) {
                if (entries.contains(key)) into.insert(key);
            }
        }
    }
    std::vector<std::tuple<bool, std::uint64_t, DeviceImageKeys::Key>> order;
    for (const auto& [key, entry] : entries) {
        if (kept.contains(key) || retiring.contains(key)) continue;
        const bool missed = missedKeys.contains(key);
        if (missed) {
            const bool recent = entry.lastUsed >= idleBefore;
            if (demanded.contains(key) ? recent : !named.contains(key)) continue;
        }
        order.emplace_back(missed, entry.lastUsed, key);
    }
    if (order.empty()) return false;
    std::sort(order.begin(), order.end());
    if (order.size() > wanted) order.resize(wanted);
    std::set<DeviceImageKeys::Key> staged;
    for (const auto& [missed, used, key] : order) staged.insert(key);
    commitEviction(staged, recorder);
    return true;
}

void TextureService::commitEviction(std::set<DeviceImageKeys::Key>& staged, Recorder& recorder) {
    const std::vector selected(staged.begin(), staged.end());
    retiring.merge(staged);
    try {
        retireNow(recorder);
    } catch (...) {
        for (const auto& key : selected) {
            if (table.Find(key).has_value()) retiring.erase(key);
        }
        ++victimEpoch;
        throw;
    }
    totals.evicted += selected.size();
}

void TextureService::retireNow(Recorder& recorder) {
    if (retiring.empty()) return;
    for (const auto& key : retiring) {
        const auto found = entries.find(key);
        if (found == entries.end()) continue;
        const auto& resolution = found->second.resolution;
        if (resolution.owner != nullptr)
            Require(recorder.KeepWithOutstanding(resolution.owner), "could not retain an outstanding bindless image");
        if (resolution.samplerOwner != nullptr)
            Require(recorder.KeepWithOutstanding(resolution.samplerOwner), "could not retain an outstanding bindless sampler");
    }
    const auto dropped = table.Retire([&](const DeviceImageKeys::Key& key, const DeviceImageValue&) { return retiring.contains(key); });
    static_cast<void>(dropped);
    ++evictionEpoch;
    for (const auto& key : retiring) {
        if (!entries.contains(key)) continue;
        releaseResolution(take(key), recorder);
        ++totals.retired;
    }
    retiring.clear();
}

void TextureService::checkRefusalMapping(Recorder& recorder) {
    const auto serial = memory->MappingSerial();
    if (serial == refusalMappingSerial) return;
    decltype(retiring) invalidated;
    std::uint64_t keptRefusals = 0;
    for (const auto& [key, entry] : entries) {
        if (entry.value.fault == 0u) continue;
        if (entry.retryProducer && entry.resolution.bytes != 0u &&
            memory->Mapped(entry.resolution.address, static_cast<std::size_t>(entry.resolution.bytes))) continue;
        if (permanentRefusals.contains(key)) ++keptRefusals;
        else invalidated.insert(key);
    }
    retiring.merge(invalidated);
    retireNow(recorder);
    totals.keptRefusals += keptRefusals;
    refusalMappingSerial = serial;
}

void TextureService::checkMapping(Recorder& recorder) {
    checkRefusalMapping(recorder);
    const auto serial = memory->MappingSerial();
    if (serial == mappingSerial) return;
    bool woke = false;
    for (auto it = tables.begin(); it != tables.end();) {
        auto& tracked = it->second;
        if (tracked.state == TableState::Done) {
            const bool mapped = memory->Mapped(tracked.registration.base, static_cast<std::size_t>(tracked.span));
            if (!mapped) {
                ids.erase(tracked.registration);
                it = tables.erase(it);
                ++victimEpoch;
                ++totals.unmapped;
                continue;
            }
            if (tracked.unmapped && !options.lazy) {
                queue.push_back(it->first);
                tracked.unmapped = false;
                tracked.state = TableState::Queued;
                woke = true;
            }
        }
        ++it;
    }
    if (woke) changed.notify_all();
    for (const auto& [key, entry] : entries) {
        if (entry.value.fault != 0u || entry.resolution.bytes == 0 || memory->Mapped(entry.resolution.address, 1u)) continue;
        retiring.insert(key);
        ++totals.unmapped;
    }
    retireNow(recorder);
    mappingSerial = serial;
}

void TextureService::Serve(std::span<const std::uint64_t> served, Recorder& recorder) {
    Require(GuestMemory::GpuMutex().HeldByThisThread(), "the texture service publishes only under the GPU lock");
    const auto started = std::chrono::steady_clock::now();
    serveStages.fill(0u);
    serveMark = started;
    {
        Lock lock(mutex);
        markServe(ServeStage::Lock);
        checkRefusalMapping(recorder);
        retireNow(recorder);
        const auto serial = recorder.OpenSerial();
        seenSerial = std::max(seenSerial, serial);
        for (const auto id : served) {
            auto found = tables.find(id);
            Require(found != tables.end(), "the texture service was asked to serve a table it does not hold (unregistered or unmapped)");
            auto& tracked = found->second;
            tracked.lastUsed = serial;
            if (std::exchange(tracked.servedFrame, frame) != frame) ++totals.servedTables;
            if (const auto [memoryFrame, fresh] = servedMemories.try_emplace(tracked.registration.base, frame); fresh || std::exchange(memoryFrame->second, frame) != frame) ++totals.servedMemories;
        }
        serving.assign(served.begin(), served.end());
        serveSerial = serial;
        ++victimEpoch;
        try {
            for (const auto id : served) {
                auto& tracked = tables.at(id);
                if (tracked.state == TableState::Done && tracked.unmapped && !options.lazy && memory->Mapped(tracked.registration.base, static_cast<std::size_t>(tracked.span))) {
                    tracked.unmapped = false;
                    tracked.state = TableState::Queued;
                }
                if (tracked.state == TableState::Done) redecode(tracked, lock);
                else prepareServedTable(tracked, lock);
            }
            markServe(ServeStage::Decode);
            for (const auto id : served) {
                auto& tracked = tables.at(id);
                if (tracked.state == TableState::Prepared) commitTable(tracked, recorder, lock, tracked.pending.size());
                if (tracked.state == TableState::Done && needsBinding(tracked)) reverify(tracked, recorder, lock);
                markServe(ServeStage::Names);
                revalidateServed(tracked, recorder, lock);
            }
            resolveMisses(recorder, lock);
            refreshPerUse(served, recorder, lock);
            retireNow(recorder);
            markServe(ServeStage::Finish);
        } catch (...) {
            if (!lock.owns_lock()) lock.lock();
            serving.clear();
            serveSerial = 0;
            ++victimEpoch;
            throw;
        }
        serving.clear();
        serveSerial = 0;
        ++victimEpoch;
        ++totals.serves;
    }
    table.Publish(recorder);
    markServe(ServeStage::Publish);
    std::lock_guard lock(mutex);
    for (std::size_t stage = 0; stage < serveStages.size(); ++stage) totals.stageNanoseconds[stage] += serveStages[stage];
    totals.serveNanoseconds += Elapsed(started);
}

void TextureService::Publish(Recorder& recorder) {
    Require(GuestMemory::GpuMutex().HeldByThisThread(), "the texture service publishes only under the GPU lock");
    const auto started = std::chrono::steady_clock::now();
    {
        Lock lock(mutex);
        retireNow(recorder);
        resolveMisses(recorder, lock);
        retireNow(recorder);
        ++totals.serves;
    }
    table.Publish(recorder);
    std::lock_guard lock(mutex);
    totals.serveNanoseconds += Elapsed(started);
}

std::uint64_t TextureService::PresentSerial(Recorder& recorder) {
    const auto counts = table.Totals();
    std::lock_guard lock(mutex);
    if (counts.rings == lastRings) return 0u;
    recorder.Submit();
    lastRings = counts.rings;
    return recorder.Submissions();
}

TextureService::PresentCollection TextureService::collectForPresent(std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges) const {
    std::ranges::sort(ranges);
    const auto repeated = std::ranges::unique(ranges);
    ranges.erase(repeated.begin(), repeated.end());
    PresentCollection result;
    const auto collect = [&](std::uint64_t begin, std::uint64_t end) { return memory->CollectForPresent(begin, static_cast<std::size_t>(end - begin)); };
    for (std::size_t first = 0; first < ranges.size();) {
        const auto begin = ranges[first].first;
        auto end = ranges[first].second;
        auto next = first + 1u;
        for (; next < ranges.size() && ranges[next].first <= end; ++next) end = std::max(end, ranges[next].second);
        if (collect(begin, end)) {
            result.collected.emplace_back(begin, end);
        } else {
            for (const auto& range : std::span(ranges).subspan(first, next - first)) (collect(range.first, range.second) ? result.collected : result.failed).push_back(range);
        }
        first = next;
    }
    return result;
}

void TextureService::PrepareRevalidation() {
    const auto started = std::chrono::steady_clock::now();
    struct Candidate {
        DeviceImageKeys::Key key;
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        std::uint64_t generation = 0;
    };
    std::vector<Candidate> candidates;
    const auto mapping = memory->MappingSerial();
    {
        Lock lock(mutex);
        early.clear();
        earlyCollected.clear();
        candidates.reserve(liveKeys.size());
        for (const auto& key : liveKeys) {
            const auto& entry = entries.at(key);
            if (entry.resolution.owner == nullptr || entry.resolution.bytes == 0) continue;
            candidates.push_back({key, entry.resolution.address, entry.resolution.bytes, entry.resolution.generation});
        }
    }
    std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
    ranges.reserve(candidates.size());
    for (const auto& candidate : candidates) ranges.emplace_back(candidate.address, candidate.address + candidate.bytes);
    auto collected = collectForPresent(std::move(ranges)).collected;
    std::erase_if(candidates, [&](const Candidate& candidate) { return memory->Unchanged(candidate.address, static_cast<std::size_t>(candidate.bytes), candidate.generation); });
    std::vector<BindlessPrepared> prepared;
    prepared.reserve(candidates.size());
    for (const auto& candidate : candidates) {
        auto item = prepare(candidate.key);
        if (!item.Refused()) prepared.push_back(std::move(item));
    }
    Lock lock(mutex);
    early.clear();
    for (auto& item : prepared) {
        const auto key = item.key;
        early.insert_or_assign(key, std::move(item));
    }
    earlyCollected = std::move(collected);
    earlyMapping = mapping;
    totals.earlyPrepared += early.size();
    totals.earlyNanoseconds += Elapsed(started);
}

void TextureService::Revalidate(Recorder& recorder) {
    const auto started = std::chrono::steady_clock::now();
    Lock lock(mutex);
    auto prepared = std::exchange(early, {});
    auto collected = std::exchange(earlyCollected, {});
    if (memory->MappingSerial() != earlyMapping) {
        totals.earlyDropped += prepared.size();
        prepared.clear();
        collected.clear();
    }
    checkMapping(recorder);
    std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
    for (const auto& key : liveKeys) {
        const auto& resolution = entries.at(key).resolution;
        const auto end = resolution.address + resolution.bytes;
        const auto after = std::ranges::upper_bound(collected, resolution.address, {}, &std::pair<std::uint64_t, std::uint64_t>::first);
        if (resolution.bytes != 0u && (after == collected.begin() || std::prev(after)->second < end)) ranges.emplace_back(resolution.address, end);
    }
    lock.unlock();
    const auto collectStarted = std::chrono::steady_clock::now();
    const auto uncollected = collectForPresent(std::move(ranges)).failed;
    const auto collectNanoseconds = Elapsed(collectStarted);
    lock.lock();
    totals.revalidateCollectNanoseconds += collectNanoseconds;
    const auto checkStarted = std::chrono::steady_clock::now();
    std::vector<Entry*> scanned;
    scanned.reserve(liveKeys.size());
    for (const auto& key : liveKeys) scanned.push_back(&entries.at(key));
    scanProducers(scanned);
    std::vector<std::pair<DeviceImageKeys::Key, bool>> stale;
    std::size_t index = 0;
    for (const auto& key : liveKeys) {
        const auto& entry = *scanned[index++];
        if (entry.retryProducer) {
            if (!entry.producerPending) stale.emplace_back(key, false);
            continue;
        }
        ++totals.revalidated;
        const auto begin = entry.resolution.address;
        const auto bytes = entry.resolution.bytes;
        const bool covered = !std::binary_search(uncollected.begin(), uncollected.end(), std::pair{begin, begin + bytes});
        const bool unchanged = bytes == 0u || (covered && memory->Unchanged(begin, static_cast<std::size_t>(bytes), entry.resolution.generation));
        if (!entry.producerPending && unchanged && resolver->Current(entry.resolution)) continue;
        stale.emplace_back(key, entry.producerPending);
    }
    totals.revalidateCheckNanoseconds += Elapsed(checkStarted);
    for (const auto& [key, pending] : stale) {
        if (!entries.contains(key)) continue;
        ++totals.stale;
        const auto now = pendingNow(key, pending);
        const auto found = prepared.find(key);
        if (found == prepared.end()) {
            replace(key, recorder, lock, nullptr, now);
            continue;
        }
        const auto item = std::move(found->second);
        prepared.erase(found);
        replace(key, recorder, lock, now ? nullptr : &item, now);
    }
    totals.earlyDropped += prepared.size();
    const auto open = recorder.OpenSerial();
    seenSerial = std::max(seenSerial, open);
    const auto idleBefore = open > options.idleSubmits ? open - options.idleSubmits : 0u;
    evictOverBudget(recorder, idleBefore, currentBudget());
    if (options.maxIdleTables != 0u && tables.size() > options.maxIdleTables && idleBefore != 0) {
        std::vector<std::pair<std::uint64_t, std::uint64_t>> reclaimable;
        for (const auto& [id, tracked] : tables) {
            const auto used = std::max(tracked.lastUsed, tracked.primedSerial);
            if (tracked.state == TableState::Done && used != 0u && used < idleBefore) reclaimable.emplace_back(used, id);
        }
        std::sort(reclaimable.begin(), reclaimable.end());
        for (const auto& [used, id] : reclaimable) {
            if (tables.size() <= options.maxIdleTables) break;
            const auto found = tables.find(id);
            if (found == tables.end()) continue;
            ids.erase(found->second.registration);
            tables.erase(found);
            ++victimEpoch;
        }
    }
    retireNow(recorder);
    totals.revalidateNanoseconds += Elapsed(started);
}

void TextureService::AfterPresentWait(Recorder& recorder, std::uint64_t waitedNanoseconds) {
    {
        std::lock_guard lock(mutex);
        ++frame;
        presentSerials.push_back(recorder.OpenSerial());
        if (presentSerials.size() > options.idlePresents + 1u) presentSerials.pop_front();
        if (waitedNanoseconds != 0) {
            ++totals.presentWaits;
            totals.presentWaitNanoseconds += waitedNanoseconds;
        }
    }
    Revalidate(recorder);
    table.ForgetReportedMisses();
    const auto started = std::chrono::steady_clock::now();
    Lock lock(mutex);
    resolveMisses(recorder, lock);
    retireNow(recorder);
    totals.publishNanoseconds += Elapsed(started);
}

std::optional<DeviceImageValue> TextureService::Find(const DeviceImageKeys::Key& key) const {
    std::lock_guard lock(mutex);
    const auto found = entries.find(key);
    if (found == entries.end()) return std::nullopt;
    return found->second.value;
}

std::shared_ptr<void> TextureService::Owner(const DeviceImageKeys::Key& key) const {
    std::lock_guard lock(mutex);
    const auto found = entries.find(key);
    if (found == entries.end()) return nullptr;
    return found->second.resolution.owner;
}

VkImageView TextureService::ImageSlotView(std::uint32_t slot) const {
    std::lock_guard lock(mutex);
    const auto found = std::ranges::find_if(imageSlots, [&](const auto& image) { return image.second.slot == slot; });
    return found == imageSlots.end() ? VK_NULL_HANDLE : found->first;
}

std::optional<std::string> TextureService::Rejection(std::uint32_t fault) const {
    std::lock_guard lock(mutex);
    if (fault == 0u || fault > rejections.size()) return std::nullopt;
    return rejections[fault - 1u];
}

std::size_t TextureService::queueDepth() const {
    std::size_t depth = queue.size();
    for (const auto& batch : missBatches) depth += batch.size();
    for (const auto& [id, tracked] : tables) depth += tracked.pending.size() + (tracked.state == TableState::Reading ? 1u : 0u);
    return depth;
}

void TextureService::hostBytes(Counts& counts) const {
    const auto vectorBytes = [](const auto& values) { return static_cast<std::uint64_t>(values.capacity() * sizeof(values[0])); };
    counts.tables = tables.size();
    counts.tableHostBytes = 0;
    std::set<const BindlessUse*> accountedUses;
    for (const auto& [id, tracked] : tables) {
        counts.tableHostBytes += sizeof(tracked) + vectorBytes(tracked.words) + vectorBytes(tracked.pageGenerations) + vectorBytes(tracked.pending) + vectorBytes(tracked.proofs);
        counts.tableHostBytes += vectorBytes(tracked.perUse) + vectorBytes(tracked.rewritten) + vectorBytes(tracked.named);
        if (const auto& list = tracked.surfaceList; list != nullptr) counts.tableHostBytes += sizeof(*list) + vectorBytes(list->keys) + vectorBytes(list->entries) + vectorBytes(list->ranges) + vectorBytes(list->order) + vectorBytes(list->firsts);
        const auto& uses = tracked.registration.uses;
        if (accountedUses.insert(uses.data()).second) counts.tableHostBytes += uses.size() * sizeof(BindlessUse);
    }
    counts.entryHostBytes = entries.size() * (sizeof(DeviceImageKeys::Key) + sizeof(Entry) + 2u * sizeof(void*)) + entries.bucket_count() * sizeof(void*);
    counts.rejections = rejections.size();
    counts.rejectionHostBytes = (rejectionIndex.size() + permanentRefusals.size()) * (sizeof(DeviceImageKeys::Key) + 4u * sizeof(void*));
    for (const auto& rejection : rejections) counts.rejectionHostBytes += sizeof(rejection) + rejection.capacity();
}

TextureService::Counts TextureService::Totals() const {
    std::lock_guard lock(mutex);
    auto counts = totals;
    counts.queued = queueDepth();
    counts.entries = entries.size();
    counts.liveEntries = liveKeys.size();
    counts.imageSlots = imageSlots.size();
    counts.samplerSlots = samplerSlots.size();
    counts.pinnedBytes = pinnedBytes;
    counts.budgetBytes = budgetBytes;
    hostBytes(counts);
    return counts;
}

std::string TextureService::TakeFrameLine(std::uint64_t oldPathNanoseconds) {
    const auto ring = table.Totals();
    const auto now = Totals();
    std::lock_guard lock(mutex);
    const auto dropped = ring.dropped - lastDropped;
    lastDropped = ring.dropped;
    const auto records = ring.misses - lastRecords;
    lastRecords = ring.misses;
    const auto clears = ring.seenClears - lastSeenClears;
    lastSeenClears = ring.seenClears;
    const auto oldPath = oldPathNanoseconds - std::min(oldPathNanoseconds, reportedOldPath);
    reportedOldPath = oldPathNanoseconds;
    const auto delta = [](std::uint64_t current, std::uint64_t previous) { return static_cast<unsigned long long>(current - previous); };
    std::string refusals;
    for (std::size_t kind = 0; kind < RefusalKindNames.size(); ++kind) {
        refusals += kind == 0u ? "" : ", ";
        refusals += RefusalKindNames[kind];
        refusals += ' ';
        refusals += std::to_string(now.refusals[kind] - reported.refusals[kind]);
    }
    char text[2048];
    std::snprintf(text, sizeof(text), "[bindless] frame %llu: misses %llu (%llu dropped), created %llu, refused %llu, primed %llu tables (%llu records, %llu new keys, primer %.1f ms), re-decoded %llu pages (%llu records changed), served-checked %llu (%llu stale), queue %llu, revalidated %llu (%llu stale, %llu per-use, %llu dcc), retired %llu (%llu unmapped, %llu evicted, %llu full), serve %.1f ms over %llu calls, present wait %.1f ms, entries %llu, slots %llu+%llu, pinned %.1f MiB of a %llu MiB budget, old-path resolve %.1f ms, refusals (%s), kept refusals %llu, host: tables %llu (%.1f MiB), entries %.1f MiB, rejections %llu (%.1f MiB), miss ring: %llu records, %llu set clears; revalidate %.1f ms under the GPU lock (collect %.1f, check %.1f, prepare %.1f, commit %.1f), publish %.1f ms, early prepare %.1f ms off the lock (%llu prepared, %llu used, %llu dropped), kept recent %llu (APS5_BINDLESS_KEEP_RECENT %s, %llu presents)",
        static_cast<unsigned long long>(frame), delta(now.misses, reported.misses), static_cast<unsigned long long>(dropped), delta(now.created, reported.created), delta(now.refused, reported.refused), delta(now.primed, reported.primed), delta(now.primedRecords, reported.primedRecords), delta(now.primedKeys, reported.primedKeys), Milliseconds(now.primerNanoseconds - reported.primerNanoseconds), delta(now.pagesChanged, reported.pagesChanged), delta(now.recordsChanged, reported.recordsChanged), delta(now.servedChecked, reported.servedChecked), delta(now.servedStale, reported.servedStale), static_cast<unsigned long long>(now.queued), delta(now.revalidated, reported.revalidated), delta(now.stale, reported.stale), delta(now.refreshed, reported.refreshed), delta(now.dccRefreshed, reported.dccRefreshed), delta(now.retired, reported.retired), delta(now.unmapped, reported.unmapped), delta(now.evicted, reported.evicted), delta(now.fullEvictions, reported.fullEvictions), Milliseconds(now.serveNanoseconds - reported.serveNanoseconds), delta(now.serves, reported.serves), Milliseconds(now.presentWaitNanoseconds - reported.presentWaitNanoseconds), static_cast<unsigned long long>(now.entries), static_cast<unsigned long long>(now.imageSlots), static_cast<unsigned long long>(now.samplerSlots), static_cast<double>(now.pinnedBytes) / static_cast<double>(1u << 20u), static_cast<unsigned long long>(now.budgetBytes >> 20u), Milliseconds(oldPath), refusals.c_str(), delta(now.keptRefusals, reported.keptRefusals), static_cast<unsigned long long>(now.tables), static_cast<double>(now.tableHostBytes) / static_cast<double>(1u << 20u), static_cast<double>(now.entryHostBytes) / static_cast<double>(1u << 20u), static_cast<unsigned long long>(now.rejections), static_cast<double>(now.rejectionHostBytes) / static_cast<double>(1u << 20u), static_cast<unsigned long long>(records), static_cast<unsigned long long>(clears), Milliseconds(now.revalidateNanoseconds - reported.revalidateNanoseconds), Milliseconds(now.revalidateCollectNanoseconds - reported.revalidateCollectNanoseconds), Milliseconds(now.revalidateCheckNanoseconds - reported.revalidateCheckNanoseconds), Milliseconds(now.replacePrepareNanoseconds - reported.replacePrepareNanoseconds), Milliseconds(now.replaceCommitNanoseconds - reported.replaceCommitNanoseconds), Milliseconds(now.publishNanoseconds - reported.publishNanoseconds), Milliseconds(now.earlyNanoseconds - reported.earlyNanoseconds), delta(now.earlyPrepared, reported.earlyPrepared), delta(now.earlyUsed, reported.earlyUsed), delta(now.earlyDropped, reported.earlyDropped), delta(now.keptRecent, reported.keptRecent), RuntimeSwitches::Set(RuntimeSwitch::BindlessKeepRecent) ? "set" : "unset", static_cast<unsigned long long>(options.keepPresents));
    char names[320];
    std::snprintf(names, sizeof(names), ", names: %llu whole tables, %llu changed records, %llu surface lists (%llu surfaces), %llu mode refusals not stored, %llu split walks, served ranges: %llu proved, %llu checked", delta(now.boundTables, reported.boundTables), delta(now.boundRecords, reported.boundRecords), delta(now.surfaceRebuilds, reported.surfaceRebuilds), delta(now.surfacesListed, reported.surfacesListed), delta(now.unstoredRefusals, reported.unstoredRefusals), delta(now.splitWalks, reported.splitWalks), delta(now.provedRanges, reported.provedRanges), delta(now.checkedRanges, reported.checkedRanges));
    const auto stage = [&](ServeStage index) { return Milliseconds(now.stageNanoseconds[static_cast<std::size_t>(index)] - reported.stageNanoseconds[static_cast<std::size_t>(index)]); };
    char stages[480];
    std::snprintf(stages, sizeof(stages), " (%llu adopted; opened: %llu uncollected, %llu unproved, %llu pending, %llu written), served %llu tables in %llu memories, serve ms: lock %.2f, decode %.2f, names %.2f, list %.2f, collect %.2f, prove %.2f, check %.2f, replace %.2f, finish %.2f, publish %.2f", delta(now.adoptedRanges, reported.adoptedRanges), delta(now.openedUncollected, reported.openedUncollected), delta(now.openedUnproved, reported.openedUnproved), delta(now.openedPending, reported.openedPending), delta(now.openedWritten, reported.openedWritten), delta(now.servedTables, reported.servedTables), delta(now.servedMemories, reported.servedMemories), stage(ServeStage::Lock), stage(ServeStage::Decode), stage(ServeStage::Names), stage(ServeStage::List), stage(ServeStage::Collect), stage(ServeStage::Prove), stage(ServeStage::Check), stage(ServeStage::Replace), stage(ServeStage::Finish), stage(ServeStage::Publish));
    if (servedMemories.size() > options.maxIdleTables) servedMemories.clear();
    reported = now;
    return std::string(text) + names + stages;
}

}
