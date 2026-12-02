#include "prx/libSceAgcDriver/Execution/include/ProfileOutput.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Draw/DrawTiming.hpp"
#include <atomic>
#include <cstdio>
#include <string>

namespace AgcDriver::DriverDetail {

namespace {

std::atomic<std::uint64_t> countedPackets{0}, countedDrawn{0}, countedHanded{0}, countedHandedDrawn{0};

std::string phaseText(const std::array<double, DrawDriverPhaseCount>& ms, std::uint64_t count, double& total) {
    std::string report;
    total = 0;
    for (std::size_t i = 0; i < DrawDriverPhaseCount; ++i) {
        char text[64];
        std::snprintf(text, sizeof(text), " %s %.1f", DrawDriverPhaseNames[i], ms[i] * 1000 / static_cast<double>(count));
        report += text;
        total += ms[i];
    }
    return report;
}

}

DrawPhaseCounts CountedDrawPhases() {
    return {countedPackets.load(std::memory_order_relaxed), countedDrawn.load(std::memory_order_relaxed), countedHanded.load(std::memory_order_relaxed), countedHandedDrawn.load(std::memory_order_relaxed)};
}

PendingDrawPhases& Driver::pendingDrawPhases() {
    static thread_local PendingDrawPhases pending;
    return pending;
}

void Driver::addDrawPhases(const std::array<double, DrawDriverPhaseCount>& ms, bool drawn, std::uint64_t captures, bool indirect) {
    countedPackets.fetch_add(1, std::memory_order_relaxed);
    if (drawn) countedDrawn.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard lock(drawPhasesMutex);
    auto& totals = drawPhaseTotals;
    for (std::size_t i = 0; i < DrawDriverPhaseCount; ++i) totals.ms[i] += ms[i];
    ++totals.packets;
    if (drawn) ++totals.drawn;
    totals.captures += captures;
    const auto kind = indirect ? 1u : 0u;
    for (std::size_t i = 0; i < DrawDriverPhaseCount; ++i) totals.kindMs[kind][i] += ms[i];
    ++totals.kindPackets[kind];
    if (drawn) ++totals.kindDrawn[kind];
    totals.kindCaptures[kind] += captures;
    const auto now = std::chrono::steady_clock::now();
    if (now - totals.lastReport < std::chrono::seconds(10)) return;
    totals.lastReport = now;
    double total = 0;
    const auto report = phaseText(totals.ms, totals.packets, total);
    std::string kinds;
    for (std::size_t kind = 0; kind < totals.kindPackets.size(); ++kind) {
        if (totals.kindPackets[kind] == 0) continue;
        double kindTotal = 0;
        const auto phases = phaseText(totals.kindMs[kind], totals.kindPackets[kind], kindTotal);
        char text[1200];
        std::snprintf(text, sizeof(text), "%s%s (%llu packets, %llu drawn, %llu captures):%s total %.1f", kinds.empty() ? "" : ";", kind == 0 ? " direct" : " indirect", static_cast<unsigned long long>(totals.kindPackets[kind]), static_cast<unsigned long long>(totals.kindDrawn[kind]), static_cast<unsigned long long>(totals.kindCaptures[kind]), phases.c_str(), kindTotal * 1000 / static_cast<double>(totals.kindPackets[kind]));
        kinds += text;
    }
    std::string finisher;
    if (totals.handed != 0) {
        double handedTotal = 0;
        const auto handedReport = phaseText(totals.finisherMs, totals.handed, handedTotal);
        char text[512];
        std::snprintf(text, sizeof(text), "; draw finisher (%llu handed draws, %llu drawn, %llu captures), us per handed draw: queue wait %.1f",static_cast<unsigned long long>(totals.handed), static_cast<unsigned long long>(totals.handedDrawn), static_cast<unsigned long long>(totals.handedCaptures), totals.queueMs * 1000 / static_cast<double>(totals.handed));
        finisher = text;
        finisher += handedReport;
        std::snprintf(text, sizeof(text), ", total %.1f (%.1f ms; queue wait %.1f ms, Graphics::Draw %.1f ms, skipped %.1f ms)", handedTotal * 1000 / static_cast<double>(totals.handed), handedTotal, totals.queueMs, totals.finisherMs[DrawRowGraphics], totals.finisherMs[DrawRowSkipped]);
        finisher += text;
    }
    AgcDriver::ProfilePrint_nid_no_patch( "[draw] driver phases (10 s, %llu draw packets, %llu drawn, %llu captures), us per packet:%s, total %.1f (%.1f ms; Graphics::Draw %.1f ms, skipped %.1f ms)%s\n", static_cast<unsigned long long>(totals.packets), static_cast<unsigned long long>(totals.drawn), static_cast<unsigned long long>(totals.captures), report.c_str(), total * 1000 / static_cast<double>(totals.packets), total, totals.ms[DrawRowGraphics], totals.ms[DrawRowSkipped], finisher.c_str());
    AgcDriver::ProfilePrint_nid_no_patch("[draw] driver phases by kind (10 s):%s\n", kinds.c_str());
    const auto comparedBytes = Driver::takeCapturedMemoryComparedBytes();
    AgcDriver::ProfilePrint_nid_no_patch("[draw] captured-memory compare bytes (10 s): program code %llu, header %llu, captured runs %llu\n", static_cast<unsigned long long>(comparedBytes[0]), static_cast<unsigned long long>(comparedBytes[1]), static_cast<unsigned long long>(comparedBytes[2]));
    totals.ms = {};
    totals.packets = totals.drawn = totals.captures = 0;
    totals.finisherMs = {};
    totals.kindMs = {};
    totals.kindPackets = {};
    totals.kindDrawn = {};
    totals.kindCaptures = {};
    totals.handed = totals.handedDrawn = totals.handedCaptures = 0;
    totals.queueMs = 0;
}

void Driver::addFinisherDrawPhases(const std::array<double, DrawDriverPhaseCount>& ms, bool drawn, std::uint64_t captures, double queueMs) {
    countedHanded.fetch_add(1, std::memory_order_relaxed);
    if (drawn) countedHandedDrawn.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard lock(drawPhasesMutex);
    auto& totals = drawPhaseTotals;
    for (std::size_t i = 0; i < DrawDriverPhaseCount; ++i) totals.finisherMs[i] += ms[i];
    ++totals.handed;
    if (drawn) ++totals.handedDrawn;
    totals.handedCaptures += captures;
    totals.queueMs += queueMs;
}

void DrawPhaseTiming::Phase(DrawDriverPhase which) {
    if (!profile) return;
    const auto now = std::chrono::steady_clock::now();
    phaseMs[which] += std::chrono::duration<double, std::milli>(now - phaseLap).count();
    phaseLap = now;
}

}
