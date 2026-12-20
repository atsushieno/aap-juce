#ifndef JUCEAAP_BUS_LAYOUTS_H
#define JUCEAAP_BUS_LAYOUTS_H

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>
#include <juce_audio_processors/juce_audio_processors.h>

// AAP bus layout tags and their channel order, shared by the plugin wrapper and the host.
// See "Channel order" in aap-core docs/design/BUSES.md.
namespace juceaap {

inline std::string toAAPBusLayout(const juce::AudioChannelSet& set) {
    if (set == juce::AudioChannelSet::mono())
        return "mono";
    if (set == juce::AudioChannelSet::stereo())
        return "stereo";
    if (set == juce::AudioChannelSet::createLCR())
        return "lcr";
    if (set == juce::AudioChannelSet::quadraphonic())
        return "quad";
    if (set == juce::AudioChannelSet::create5point1())
        return "5.1";
    if (set == juce::AudioChannelSet::create7point1())
        return "7.1";
#if JUCE_MAJOR_VERSION >= 7
    if (set == juce::AudioChannelSet::create7point1point4())
        return "7.1.4";
#endif
    if (set.getAmbisonicOrder() >= 0)
        return "ambisonic(" + std::to_string(set.getAmbisonicOrder()) + ")";
    return "discrete(" + std::to_string(set.size()) + ")";
}

// The size of the result may differ from `channelCount` if the tag does not match it.
inline juce::AudioChannelSet fromAAPBusLayout(const char* layout, int32_t channelCount) {
    std::string tag{layout};
    if (tag == "mono")
        return juce::AudioChannelSet::mono();
    if (tag == "stereo")
        return juce::AudioChannelSet::stereo();
    if (tag == "lcr")
        return juce::AudioChannelSet::createLCR();
    if (tag == "quad")
        return juce::AudioChannelSet::quadraphonic();
    if (tag == "5.1")
        return juce::AudioChannelSet::create5point1();
    if (tag == "7.1")
        return juce::AudioChannelSet::create7point1();
#if JUCE_MAJOR_VERSION >= 7
    if (tag == "7.1.4")
        return juce::AudioChannelSet::create7point1point4();
#endif
    // JUCE supports up to the 7th order.
    int order = 0;
    if (sscanf(layout, "ambisonic(%d)", &order) == 1 && 0 <= order && order <= 7)
        return juce::AudioChannelSet::ambisonic(order);
    if (tag.empty())
        return juce::AudioChannelSet::canonicalChannelSet(channelCount);
    return juce::AudioChannelSet::discreteChannels(channelCount);
}

// The JUCE channel index within the bus, for each AAP channel. AAP uses the AAudio order, which
// differs only in 7.1 and 7.1.4: back, side, then top channels. It allocates; not for the audio thread.
inline std::vector<int> getJuceChannelsInAAPOrder(const juce::AudioChannelSet& set) {
    using Set = juce::AudioChannelSet;
    std::vector<int> ret{};
    auto tag = toAAPBusLayout(set);
    if (tag == "7.1" || tag == "7.1.4") {
        for (auto type : {Set::left, Set::right, Set::centre, Set::LFE,
                          Set::leftSurroundRear, Set::rightSurroundRear, Set::leftSurroundSide, Set::rightSurroundSide,
                          Set::topFrontLeft, Set::topFrontRight, Set::topRearLeft, Set::topRearRight}) {
            auto index = set.getChannelIndexForType(type);
            if (index >= 0)
                ret.emplace_back(index);
        }
        return ret;
    }
    for (int i = 0; i < set.size(); i++)
        ret.emplace_back(i);
    return ret;
}

} // namespace juceaap

#endif // JUCEAAP_BUS_LAYOUTS_H
