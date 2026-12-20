#pragma once
#include <stdexcept>
#include <string>
#include <vector>
#include <juce_audio_processors/juce_audio_processors.h>

// The channel order of AAP layout tags, written out from aap-core docs/design/BUSES.md.
struct ExpectedLayout {
    const char* tag;
    juce::AudioChannelSet set;
    std::vector<juce::AudioChannelSet::ChannelType> order;
};

inline std::vector<ExpectedLayout> expectedLayouts() {
    using S = juce::AudioChannelSet;
    return {
        {"mono", S::mono(), {S::centre}},
        {"stereo", S::stereo(), {S::left, S::right}},
        {"lcr", S::createLCR(), {S::left, S::right, S::centre}},
        {"quad", S::quadraphonic(), {S::left, S::right, S::leftSurround, S::rightSurround}},
        {"5.1", S::create5point1(), {S::left, S::right, S::centre, S::LFE, S::leftSurround, S::rightSurround}},
        {"7.1", S::create7point1(), {S::left, S::right, S::centre, S::LFE, S::leftSurroundRear, S::rightSurroundRear,
            S::leftSurroundSide, S::rightSurroundSide}},
        {"7.1.4", S::create7point1point4(), {S::left, S::right, S::centre, S::LFE, S::leftSurroundRear, S::rightSurroundRear,
            S::leftSurroundSide, S::rightSurroundSide, S::topFrontLeft, S::topFrontRight, S::topRearLeft, S::topRearRight}},
        {"ambisonic(1)", S::ambisonic(1), {S::ambisonicACN0, S::ambisonicACN1, S::ambisonicACN2, S::ambisonicACN3}},
    };
}

inline void check(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}
