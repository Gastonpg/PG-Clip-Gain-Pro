#include "pgclip/core/analysis_pipeline.hpp"
#include "pgclip/core/window_analysis.hpp"

#include <cmath>
#include <iostream>
#include <vector>

namespace {
int failures = 0;

void check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}

void addSine(std::vector<float>& samples, std::size_t start,
             std::size_t frames, double amplitude) {
    constexpr double pi2 = 6.28318530717958647692;
    for (std::size_t i = 0; i < frames; ++i) {
        const double time = static_cast<double>(start + i) / 48000.0;
        samples[start + i] += static_cast<float>(
            amplitude * std::sin(pi2 * 750.0 * time));
    }
}
}

int main() {
    using namespace pgclip;
    const AudioFormat format{48000U, 1U};
    const AnalysisConfig analysisConfig{480U, 480U, 1U};
    std::vector<float> audio(12U * 480U, 0.0F);
    addSine(audio, 0U, audio.size(), 0.001);
    addSine(audio, 2U * 480U, 2U * 480U, 0.1);
    addSine(audio, 6U * 480U, 2U * 480U, 0.05);
    addSine(audio, 10U * 480U, 2U * 480U, 0.2);

    const auto analysis = analyzeWindowDescriptors(
        AudioBufferView{format, static_cast<FrameIndex>(audio.size()), audio.data()},
        analysisConfig);
    const auto built = buildSharedAnalysisSnapshot(
        CaptureDescriptor{format, static_cast<FrameIndex>(audio.size()),
                          CaptureState::Complete, false},
        analysisConfig, analysis);
    check(built.status == SnapshotBuildStatus::Ready && built.snapshot,
          "construct immutable shared snapshot");

    if (built.snapshot) {
        AnalysisPipelineConfig config;
        config.activity = ActivityDetectionConfig{12.0, 6.0, 0.2, 3.0, 1U, 2U};
        config.phraseProfiles = PhraseProfileConfig{2U, 0.5};
        config.adaptiveReference = AdaptiveReferenceConfig{2U, 0.5};
        config.clipGain = ClipGainRecommendationConfig{0.5, 6.0, 6.0, 0.5};
        config.clipGainCurve = ClipGainCurveConfig{120U, 120U};
        config.clipPeak = ClipPeakConfig{2U, 6.0, 2.0, 6.0, 0.3, 1U};
        config.clipPeakCurve = ClipPeakCurveConfig{120U, 120U};
        config.combination = CurveCombinationConfig{6.0, 12.0};

        const auto result = buildAnalysisPipeline(*built.snapshot, config);
        check(result.status == AnalysisPipelineStatus::Ready,
              "run both independent engines and safety coordinator");
        check(result.activity.windows.size() == built.snapshot->windows().size(),
              "share one activity map across both engines");
        check(result.clipGainRecommendations.status ==
                  ClipGainRecommendationStatus::Ready,
              "produce independent Clip Gain recommendations");
        check(result.clipPeakEvents.status == ClipPeakStatus::Ready,
              "produce independent Clip Peak events");
        check(!result.combinedCurve.points.empty(),
              "publish a combined static curve for downstream review");
        check(result.judges.evaluated,
              "run all five specialist judges and final arbiter");
        check(std::isfinite(result.judges.finalArbiter.score),
              "publish a finite final arbitration score");
        if (result.judges.approved) {
            check(!result.judges.approvedCurve.points.empty(),
                  "publish only the judge-approved static curve");
        } else {
            check(result.judges.approvedCurve.points.empty(),
                  "withhold the curve when the arbiter rejects it");
        }

        config.combination.maximumCombinedBoostDb = 0.0;
        const auto limited = buildAnalysisPipeline(*built.snapshot, config);
        check(limited.status == AnalysisPipelineStatus::Ready,
              "complete coordination when the safety ceiling is tightened");
        bool boostWithinLimit = true;
        for (const auto& point : limited.combinedCurve.points) {
            if (point.gainDb > 1.0e-9) {
                boostWithinLimit = false;
            }
        }
        check(boostWithinLimit,
              "clamp combined boost to the configured safety ceiling");
    }


    // End-to-end regression: a short pause bridged into one phrase must
    // remain at unity gain in the final coordinated curve.
    std::vector<float> pauseAudio(12U * 480U, 0.0F);
    addSine(pauseAudio, 0U, pauseAudio.size(), 0.001);
    addSine(pauseAudio, 1U * 480U, 2U * 480U, 0.1);
    addSine(pauseAudio, 4U * 480U, 2U * 480U, 0.1);
    addSine(pauseAudio, 8U * 480U, 2U * 480U, 0.08);
    const auto pauseAnalysis = analyzeWindowDescriptors(
        AudioBufferView{
            format, static_cast<FrameIndex>(pauseAudio.size()),
            pauseAudio.data()
        },
        analysisConfig);
    const auto pauseSnapshot = buildSharedAnalysisSnapshot(
        CaptureDescriptor{
            format, static_cast<FrameIndex>(pauseAudio.size()),
            CaptureState::Complete, false
        },
        analysisConfig, pauseAnalysis);
    check(pauseSnapshot.status == SnapshotBuildStatus::Ready &&
              static_cast<bool>(pauseSnapshot.snapshot),
          "build end-to-end bridged-pause fixture");

    if (pauseSnapshot.snapshot) {
        AnalysisPipelineConfig pauseConfig;
        pauseConfig.activity = ActivityDetectionConfig{
            12.0, 6.0, 0.2, 3.0, 1U, 2U
        };
        pauseConfig.phraseProfiles = PhraseProfileConfig{2U, 0.5};
        pauseConfig.adaptiveReference = AdaptiveReferenceConfig{2U, 0.5};
        pauseConfig.clipGain = ClipGainRecommendationConfig{
            0.5, 6.0, 6.0, 0.5
        };
        pauseConfig.clipGainCurve = ClipGainCurveConfig{120U, 120U};
        pauseConfig.clipPeak = ClipPeakConfig{
            2U, 6.0, 2.0, 6.0, 0.3, 1U
        };
        pauseConfig.clipPeakCurve = ClipPeakCurveConfig{120U, 120U};
        pauseConfig.combination = CurveCombinationConfig{6.0, 12.0};

        const auto pauseResult = buildAnalysisPipeline(
            *pauseSnapshot.snapshot, pauseConfig);
        check(pauseResult.status == AnalysisPipelineStatus::Ready,
              "complete full analysis pipeline with a bridged internal pause");

        bool pauseWasProtected = false;
        if (pauseResult.status == AnalysisPipelineStatus::Ready) {
            for (const auto& recommendation :
                 pauseResult.clipGainRecommendations.recommendations) {
                for (const auto& protectedRange :
                     recommendation.protectedRanges) {
                    if (protectedRange.start == 1440U &&
                        protectedRange.end == 1920U) {
                        pauseWasProtected = true;
                    }
                }
            }
        }
        check(pauseWasProtected,
              "carry the detected pause through Clip Gain recommendations");

        bool finalCurveKeepsPauseAtUnity = false;
        if (pauseResult.status == AnalysisPipelineStatus::Ready) {
            const auto& points = pauseResult.combinedCurve.points;
            bool zeroAtPauseStart = false;
            bool zeroAtPauseEnd = false;
            for (const auto& point : points) {
                if (point.frame == 1440U &&
                    std::abs(point.gainDb) < 1.0e-9) {
                    zeroAtPauseStart = true;
                }
                if (point.frame == 1920U &&
                    std::abs(point.gainDb) < 1.0e-9) {
                    zeroAtPauseEnd = true;
                }
            }
            finalCurveKeepsPauseAtUnity =
                zeroAtPauseStart && zeroAtPauseEnd;
        }
        check(finalCurveKeepsPauseAtUnity,
              "preserve unity gain at both boundaries in the final combined curve");
    }

    // Specialist-judge regression fixtures: approve a coherent phrase edit,
    // reject a correction in the wrong musical direction, and protect the
    // complete interpolated shape across a bridged pause.
    {
        PhraseProfile phrase;
        phrase.range = {0U, 200U};
        phrase.rmsLevelDb = -20.0;
        phrase.peakDb = -13.9794000867;
        phrase.crestFactor = 2.0;
        phrase.confidence = 0.95;
        phrase.eligibleForReference = true;

        AdaptiveReferenceResult reference;
        reference.status = AdaptiveReferenceStatus::Ready;
        reference.referenceRmsDb = -18.0;
        reference.medianAbsoluteDeviationDb = 1.0;
        reference.eligiblePhraseCount = 3U;

        PhraseGainRecommendation recommendation;
        recommendation.range = phrase.range;
        recommendation.correctionDb = 2.0;
        recommendation.confidence = 0.95;
        recommendation.action = GainRecommendationAction::Adjust;

        ClipPeakResult noPeaks;
        noPeaks.status = ClipPeakStatus::Ready;

        GainCurve coherent;
        coherent.points = {{0U, 0.0}, {100U, 2.0}, {200U, 0.0}};
        const auto approved = runFiveJudges(
            {phrase}, reference, {recommendation}, noPeaks,
            coherent, 200U);
        check(approved.evaluated && approved.approved,
              "approve a coherent, correctly directed phrase correction");
        check(approved.approvedCurve.points.size() == coherent.points.size(),
              "publish the complete judge-approved static curve");

        PhraseProfile expressivePhrase = phrase;
        expressivePhrase.internalLevelSpreadDb = 12.0;
        const auto expressiveDecision = runFiveJudges(
            {expressivePhrase}, reference, {recommendation}, noPeaks,
            coherent, 200U);
        check(expressiveDecision.musicalInterpretation.score <
                  approved.musicalInterpretation.score,
              "reduce musical-judge confidence for highly variable phrase dynamics");

        expressivePhrase.eligibleForReference = false;
        const auto expressiveRecommendation = recommendClipGain(
            {expressivePhrase}, reference,
            ClipGainRecommendationConfig{0.5, 6.0, 6.0, 0.5});
        check(expressiveRecommendation.status == ClipGainRecommendationStatus::Ready &&
                  expressiveRecommendation.recommendations.size() == 1U &&
                  expressiveRecommendation.recommendations.front().action ==
                      GainRecommendationAction::Abstain,
              "abstain from automatic phrase leveling when internal dynamics exceed the safe spread");

        // The arbiter must reject an edit aimed at a phrase that the
        // profile stage explicitly excluded from the adaptive reference.
        PhraseProfile untrustedPhrase = phrase;
        untrustedPhrase.range = {200U, 400U};
        untrustedPhrase.eligibleForReference = false;
        PhraseGainRecommendation untrustedRecommendation = recommendation;
        untrustedRecommendation.range = untrustedPhrase.range;
        untrustedRecommendation.correctionDb = 2.0;
        untrustedRecommendation.action = GainRecommendationAction::Adjust;
        GainCurve untrustedCurve;
        untrustedCurve.points = {
            {0U, 0.0}, {100U, 0.0}, {200U, 0.0},
            {300U, 2.0}, {400U, 0.0}
        };
        const auto untrustedDecision = runFiveJudges(
            {phrase, untrustedPhrase}, reference,
            {untrustedRecommendation}, noPeaks, untrustedCurve, 400U);
        check(untrustedDecision.evaluated && !untrustedDecision.approved &&
                  untrustedDecision.adaptiveLeveling.veto,
              "veto Clip Gain adjustments targeting a phrase excluded from the reference");

        // Review-only peak events are informational and may never carry an
        // attenuation recommendation into the final decision.
        PeakEvent contradictoryReview;
        contradictoryReview.range = {40U, 80U};
        contradictoryReview.confidence = 0.9;
        contradictoryReview.peakDb = -3.0;
        contradictoryReview.localMedianPeakDb = -9.0;
        contradictoryReview.excessDb = 6.0;
        contradictoryReview.crestFactor = 3.0;
        contradictoryReview.action = PeakEventAction::Review;
        contradictoryReview.suggestedAttenuationDb = -1.0;
        ClipPeakResult malformedReview;
        malformedReview.status = ClipPeakStatus::Ready;
        malformedReview.events.push_back(contradictoryReview);
        const auto reviewDecision = runFiveJudges(
            {phrase}, reference, {recommendation}, malformedReview,
            coherent, 200U);
        check(reviewDecision.evaluated && !reviewDecision.approved &&
                  reviewDecision.transientProtection.veto,
              "veto contradictory Clip Peak review events carrying attenuation");

        PeakEvent excessiveAttenuation = contradictoryReview;
        excessiveAttenuation.action = PeakEventAction::Attenuate;
        excessiveAttenuation.suggestedAttenuationDb = -8.0;
        ClipPeakResult excessivePeakResult;
        excessivePeakResult.status = ClipPeakStatus::Ready;
        excessivePeakResult.events.push_back(excessiveAttenuation);
        const auto excessivePeakDecision = runFiveJudges(
            {phrase}, reference, {recommendation}, excessivePeakResult,
            coherent, 200U);
        check(excessivePeakDecision.evaluated &&
                  !excessivePeakDecision.approved &&
                  excessivePeakDecision.transientProtection.veto,
              "veto Clip Peak attenuation stronger than the measured local peak excess");

        PeakEvent inconsistentPeak = contradictoryReview;
        inconsistentPeak.action = PeakEventAction::Review;
        inconsistentPeak.suggestedAttenuationDb = 0.0;
        inconsistentPeak.excessDb = 2.0;
        ClipPeakResult inconsistentPeakResult;
        inconsistentPeakResult.status = ClipPeakStatus::Ready;
        inconsistentPeakResult.events.push_back(inconsistentPeak);
        const auto inconsistentPeakDecision = runFiveJudges(
            {phrase}, reference, {recommendation}, inconsistentPeakResult,
            coherent, 200U);
        check(inconsistentPeakDecision.evaluated &&
                  !inconsistentPeakDecision.approved &&
                  inconsistentPeakDecision.transientProtection.veto,
              "veto Clip Peak events whose excess metric contradicts their peak measurements");

        recommendation.correctionDb = -2.0;
        const auto wrongDirection = runFiveJudges(
            {phrase}, reference, {recommendation}, noPeaks,
            coherent, 200U);
        check(wrongDirection.evaluated && !wrongDirection.approved &&
                  wrongDirection.adaptiveLeveling.veto,
              "veto a phrase correction that moves away from the adaptive reference");

        // A correctly directed correction must also stop at the reference;
        // otherwise a forged recommendation could overshoot and create a
        // louder/softer phrase than the adaptive target.
        recommendation.correctionDb = 2.1;
        const auto overshoot = runFiveJudges(
            {phrase}, reference, {recommendation}, noPeaks,
            coherent, 200U);
        check(overshoot.evaluated && !overshoot.approved &&
                  overshoot.adaptiveLeveling.veto,
              "veto Clip Gain corrections that overshoot the adaptive reference");

        recommendation.correctionDb = 0.0;
        const auto zeroAdjust = runFiveJudges(
            {phrase}, reference, {recommendation}, noPeaks,
            coherent, 200U);
        check(zeroAdjust.evaluated && !zeroAdjust.approved &&
                  zeroAdjust.adaptiveLeveling.veto,
              "veto zero-gain recommendations incorrectly labeled as adjustments");

        // A phrase must not receive two actionable recommendations. Even
        // identical duplicates are rejected so ordering cannot decide which
        // edit silently wins downstream.
        recommendation.correctionDb = 2.0;
        const auto duplicateRecommendation = runFiveJudges(
            {phrase}, reference, {recommendation, recommendation}, noPeaks,
            coherent, 200U);
        check(duplicateRecommendation.evaluated &&
                  !duplicateRecommendation.approved &&
                  duplicateRecommendation.adaptiveLeveling.veto,
              "veto duplicate Clip Gain recommendations for the same phrase");

        // Phrase profiles must own disjoint timeline regions. An overlapping
        // ineligible profile is still ambiguous and must block approval.
        PhraseProfile overlappingPhrase = phrase;
        overlappingPhrase.range = {100U, 300U};
        overlappingPhrase.eligibleForReference = false;
        const auto overlappingPhraseDecision = runFiveJudges(
            {phrase, overlappingPhrase}, reference, {recommendation}, noPeaks,
            coherent, 300U);
        check(overlappingPhraseDecision.evaluated &&
                  !overlappingPhraseDecision.approved &&
                  overlappingPhraseDecision.musicalInterpretation.veto,
              "veto overlapping phrase profiles before approving Clip Gain edits");

        PhraseProfile malformedProtectedPhrase = phrase;
        malformedProtectedPhrase.protectedRanges.push_back({190U, 210U});
        const auto malformedProtectedDecision = runFiveJudges(
            {malformedProtectedPhrase}, reference, {recommendation}, noPeaks,
            coherent, 200U);
        check(malformedProtectedDecision.evaluated &&
                  !malformedProtectedDecision.approved &&
                  malformedProtectedDecision.musicalInterpretation.veto,
              "veto malformed protected ranges outside their owning phrase");

        phrase.protectedRanges.push_back({80U, 120U});
        recommendation.correctionDb = 2.0;
        recommendation.protectedRanges = phrase.protectedRanges;
        GainCurve crossingPause;
        crossingPause.points = {{0U, 2.0}, {200U, 0.0}};
        const auto protectedPause = runFiveJudges(
            {phrase}, reference, {recommendation}, noPeaks,
            crossingPause, 200U);
        check(protectedPause.evaluated && !protectedPause.approved &&
                  protectedPause.globalCoherence.veto,
              "veto interpolated gain that crosses a protected pause");

        PeakEvent pausePeak;
        pausePeak.range = {90U, 110U};
        pausePeak.peakDb = -3.0;
        pausePeak.localMedianPeakDb = -9.0;
        pausePeak.excessDb = 6.0;
        pausePeak.crestFactor = 3.0;
        pausePeak.suggestedAttenuationDb = -2.0;
        pausePeak.confidence = 0.9;
        pausePeak.action = PeakEventAction::Attenuate;
        ClipPeakResult peakInsidePause;
        peakInsidePause.status = ClipPeakStatus::Ready;
        peakInsidePause.events.push_back(pausePeak);
        GainCurve unityCurve;
        unityCurve.points = {{0U, 0.0}, {200U, 0.0}};
        const auto protectedPeakDecision = runFiveJudges(
            {phrase}, reference, {recommendation}, peakInsidePause,
            unityCurve, 200U);
        check(protectedPeakDecision.evaluated &&
                  !protectedPeakDecision.approved &&
                  protectedPeakDecision.transientProtection.veto,
              "veto Clip Peak attenuation events overlapping a protected phrase pause");

        PeakEvent overlappingPeak = pausePeak;
        overlappingPeak.range = {100U, 130U};
        ClipPeakResult overlappingPeakEvents;
        overlappingPeakEvents.status = ClipPeakStatus::Ready;
        overlappingPeakEvents.events = {pausePeak, overlappingPeak};
        const auto overlappingPeakDecision = runFiveJudges(
            {phrase}, reference, {recommendation}, overlappingPeakEvents,
            unityCurve, 200U);
        check(overlappingPeakDecision.evaluated &&
                  !overlappingPeakDecision.approved &&
                  overlappingPeakDecision.transientProtection.veto,
              "veto overlapping Clip Peak event ranges that could compete for the same audio");

        PeakEvent adjacentPeakA = pausePeak;
        adjacentPeakA.range = {10U, 30U};
        PeakEvent adjacentPeakB = pausePeak;
        adjacentPeakB.range = {30U, 50U};
        ClipPeakResult adjacentPeakEvents;
        adjacentPeakEvents.status = ClipPeakStatus::Ready;
        adjacentPeakEvents.events = {adjacentPeakA, adjacentPeakB};
        const auto adjacentPeakDecision = runFiveJudges(
            {phrase}, reference, {recommendation}, adjacentPeakEvents,
            unityCurve, 200U);
        check(adjacentPeakDecision.evaluated &&
                  adjacentPeakDecision.approved &&
                  !adjacentPeakDecision.transientProtection.veto,
              "allow adjacent non-overlapping Clip Peak events without a false conflict");

        PhraseGainRecommendation mismatchedProtection = recommendation;
        mismatchedProtection.protectedRanges = {{90U, 110U}};
        const auto mismatchedProtectionDecision = runFiveJudges(
            {phrase}, reference, {mismatchedProtection}, noPeaks,
            coherent, 200U);
        check(mismatchedProtectionDecision.evaluated &&
                  !mismatchedProtectionDecision.approved &&
                  mismatchedProtectionDecision.adaptiveLeveling.veto,
              "veto recommendations that alter the phrase protected-range map");
    }

    if (failures != 0) {
        std::cerr << failures << " analysis pipeline test(s) failed.\n";
        return 1;
    }
    std::cout << "All analysis pipeline tests passed.\n";
    return 0;
}
