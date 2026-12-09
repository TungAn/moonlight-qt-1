// Fixed-refresh slot planning: grid learning, frame pacing and lead release.
#include "streaming/video/ffmpeg-renderers/pacer/vrr/refreshslots.h"

#include <cassert>
#include <cstdio>

using namespace Vrr;

namespace {

constexpr uint64_t kPeriod = 16000;
constexpr uint64_t kPhase = 1000000;
constexpr uint64_t kBase = kPhase + 10 * kPeriod;

RefreshSlots learnedGrid(bool framePacing)
{
    RefreshSlots slots;
    RefreshSlots::Config config;
    config.periodUs = kPeriod;
    config.framePacing = framePacing;
    slots.configure(config);
    for (uint64_t k = 0; k < 10; ++k) {
        assert(!slots.gridValid() || k >= RefreshSlots::GridSamplesRequired);
        slots.observeRefresh(kPhase + k * kPeriod);
    }
    assert(slots.gridValid());
    assert(slots.periodUs() == kPeriod);
    return slots;
}

void gridAndPlanWithoutPacing()
{
    RefreshSlots slots = learnedGrid(false);
    assert(slots.refreshAtOrAfter(kBase) == kBase);
    assert(slots.refreshAfter(kBase) == kBase + kPeriod);

    // Ready 1 ms after a refresh: guard plus the default cutoff lead still
    // fit before the next refresh.
    const RefreshSlots::Plan plan = slots.plan(kBase + 1000, 0, kBase + 1000);
    assert(plan.valid);
    assert(plan.refreshUs == kBase + kPeriod);
    assert(plan.cutoffUs == plan.refreshUs - RefreshSlots::DefaultCutoffLeadUs);
    assert(plan.holdUntilUs == 0);
    assert(plan.release == RefreshSlots::Release::Keep);

    // Without a grid there is no plan.
    RefreshSlots empty;
    RefreshSlots::Config config;
    config.periodUs = kPeriod;
    empty.configure(config);
    assert(!empty.plan(kBase, 0, kBase).valid);
}

void cutoffLeadLearnsFromPresentations()
{
    RefreshSlots slots = learnedGrid(false);
    // Submissions 1.5 ms before their refresh made it: the cutoff lead
    // cannot be longer than that.
    for (uint64_t i = 0; i < 4; ++i) {
        const uint64_t refresh = kBase + (i + 1) * kPeriod;
        slots.observePresented(refresh - 1500, refresh, refresh - kPeriod);
    }
    assert(slots.cutoffLeadUs() == 1500);
    // One that left 500 us missed its refresh while the refresh before showed
    // its predecessor: the cutoff lies between 500 us and 1.5 ms.
    const uint64_t refresh = kBase + 6 * kPeriod;
    slots.observePresented(refresh - 500, refresh + kPeriod, refresh - 2 * kPeriod);
    assert(slots.cutoffLeadUs() == 1000);
}

struct Frame {
    RefreshSlots::Plan plan;
    uint64_t submitUs = 0;
    uint64_t shownUs = 0;
};

Frame present(RefreshSlots& slots, uint64_t index, uint64_t readyUs)
{
    Frame frame;
    frame.plan = slots.plan(readyUs, index * kPeriod, readyUs);
    assert(frame.plan.valid);
    frame.submitUs = frame.plan.holdUntilUs > readyUs ? frame.plan.holdUntilUs : readyUs;
    frame.shownUs = slots.observeSubmission(true, frame.submitUs, readyUs, frame.submitUs);
    return frame;
}

void framePacingKeepsOneFramePerRefresh()
{
    RefreshSlots slots = learnedGrid(true);
    Frame previous = present(slots, 0, kBase + 1000);
    assert(previous.shownUs == kBase + kPeriod);
    for (uint64_t i = 1; i < 8; ++i) {
        const Frame frame = present(slots, i, kBase + i * kPeriod + 1000);
        // Held only until its predecessor's refresh, shown on the next one.
        assert(frame.plan.holdUntilUs == previous.shownUs + RefreshSlots::Config{}.guardUs);
        assert(frame.shownUs == previous.shownUs + kPeriod);
        assert(frame.plan.standingUs == 0);
        assert(frame.plan.release == RefreshSlots::Release::Keep);
        previous = frame;
    }
    assert(slots.stats().slips == 0);
}

void lateFrameLeadIsReleasedOnceUnneeded()
{
    RefreshSlots slots = learnedGrid(true);
    Frame previous = present(slots, 0, kBase + 1000);
    uint64_t index = 1;
    // Early in the session a frame is ready too late for its refresh. With no
    // evidence yet it is kept and lands one refresh late.
    for (; index < 5; ++index) {
        previous = present(slots, index, kBase + index * kPeriod + 1000);
    }
    const Frame late = present(slots, index, kBase + (index + 1) * kPeriod - 1000);
    assert(late.plan.release == RefreshSlots::Release::Keep);
    assert(late.shownUs == previous.shownUs + 2 * kPeriod);
    assert(slots.stats().slips == 0);
    ++index;

    // Its successors are on time but keep that refresh of lead until the
    // frames' readiness shows it is unneeded, then one frame is dropped.
    bool released = false;
    for (; index < 400 && !released; ++index) {
        const uint64_t readyUs = kBase + index * kPeriod + 1000;
        const RefreshSlots::Plan plan = slots.plan(readyUs, index * kPeriod, readyUs);
        assert(plan.valid);
        if (plan.release == RefreshSlots::Release::Lead) {
            // Two seconds of quiet evidence first.
            assert(readyUs - late.submitUs >= RefreshSlots::ReleaseQuietUs);
            assert(plan.standingUs == kPeriod);
            assert(plan.replacementWaitUs > 0 && plan.replacementWaitUs <= 20000);
            assert(slots.observeSubmission(false, 0, 0, readyUs) == 0);
            // The successor takes the dropped frame's refresh without lead.
            ++index;
            const Frame successor = present(slots, index, kBase + index * kPeriod + 1000);
            assert(successor.shownUs == plan.refreshUs);
            assert(successor.plan.standingUs == 0);
            released = true;
            break;
        }
        assert(plan.standingUs == kPeriod);
        const uint64_t submitUs = plan.holdUntilUs > readyUs ? plan.holdUntilUs : readyUs;
        assert(slots.observeSubmission(true, submitUs, readyUs, submitUs) == plan.refreshUs);
    }
    assert(released);
    assert(slots.stats().releases == 1);
}

void persistentDisagreementRestartsTheGrid()
{
    RefreshSlots slots = learnedGrid(false);
    // A different output phase: half a period off, eight times in a row.
    for (uint64_t k = 0; k < RefreshSlots::GridSamplesRequired; ++k) {
        slots.observeRefresh(kBase + k * kPeriod + kPeriod / 2);
    }
    assert(!slots.gridValid());
    for (uint64_t k = 1; k < RefreshSlots::GridSamplesRequired; ++k) {
        slots.observeRefresh(kBase + (8 + k) * kPeriod + kPeriod / 2);
    }
    assert(slots.gridValid());
    assert(slots.refreshAtOrAfter(kBase + 20 * kPeriod) == kBase + 20 * kPeriod + kPeriod / 2);
}

}

int main()
{
    gridAndPlanWithoutPacing();
    cutoffLeadLearnsFromPresentations();
    framePacingKeepsOneFramePerRefresh();
    lateFrameLeadIsReleasedOnceUnneeded();
    persistentDisagreementRestartsTheGrid();
    std::puts("vrr-refresh-slots: all tests passed");
    return 0;
}
