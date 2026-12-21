// Runs the actual JUCE wrapper, and checks which speaker each AAP channel is for.
#include <cstdio>
#include <cstring>
#include <juce_events/juce_events.h>
#include <aap/android-audio-plugin.h>
#include <aap/ext/buses.h>
#include <aap/ext/plugin-info.h>
#include "layouts.h"

extern "C" AndroidAudioPluginFactory* GetJuceAAPFactory();

// aap::PluginHost::getInstanceById() is in libandroidaudioplugin; only the GUI JNI functions use it.
extern "C" void* aapTestNoInstanceById(void*, int) __asm__("__ZN3aap10PluginHost15getInstanceByIdEi");
extern "C" void* aapTestNoInstanceById(void*, int) { abort(); }

namespace {
constexpr int32_t FRAMES = 64, MIDI_SIZE = 4096;
constexpr float SIDECHAIN = 1000;
int numIns, numOuts;
std::vector<std::vector<float>> audio;
std::vector<uint8_t> midiIn(MIDI_SIZE), midiOut(MIDI_SIZE);
std::string processError;

// Each speaker has its own signal, so that any swapped channel shows.
class Probe : public juce::AudioProcessor {
public:
    Probe() : AudioProcessor(BusesProperties().withInput("In", juce::AudioChannelSet::stereo())
            .withInput("Sidechain", juce::AudioChannelSet::stereo()).withOutput("Out", juce::AudioChannelSet::stereo())) {}
    bool isBusesLayoutSupported(const BusesLayout& l) const override {
        return l.getMainInputChannelSet() == l.getMainOutputChannelSet() && l.getNumChannels(true, 1) <= 2;
    }
    const juce::String getName() const override { return "Probe"; }
    void prepareToPlay(double, int) override {}
    void releaseResources() override {}
    void processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override {
        auto set = getChannelLayoutOfBus(true, 0);
        auto main = getBusBuffer(buffer, true, 0), side = getBusBuffer(buffer, true, 1);
        for (int ch = 0; ch < side.getNumChannels(); ch++)
            if (side.getSample(ch, FRAMES - 1) != SIDECHAIN + ch) processError = "sidechain channel";
        for (int ch = 0; ch < set.size(); ch++)
            if (main.getSample(ch, FRAMES - 1) != (float) set.getTypeOfChannel(ch)) processError = "input channel " + std::to_string(ch);
        auto out = getBusBuffer(buffer, false, 0);
        for (int ch = 0; ch < set.size(); ch++)
            for (int i = 0; i < FRAMES; i++) out.setSample(ch, i, -(float) set.getTypeOfChannel(ch));
    }
    double getTailLengthSeconds() const override { return 0; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    juce::AudioProcessorEditor* createEditor() override { return nullptr; }
    bool hasEditor() const override { return false; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const juce::String getProgramName(int) override { return {}; }
    void changeProgramName(int, const juce::String&) override {}
    void getStateInformation(juce::MemoryBlock&) override {}
    void setStateInformation(const void*, int) override {}
};

aap_plugin_info_t getPluginInfo(aap_host_plugin_info_extension_t*, AndroidAudioPluginHost*, const char*) {
    aap_plugin_info_t info{};
    info.get_port_count = [](aap_plugin_info_t*) -> uint32_t { return numIns + numOuts + 2; };
    info.get_port = [](aap_plugin_info_t*, uint32_t index) {
        aap_plugin_info_port_t port{};
        port.context = (void*) (intptr_t) index;
        port.content_type = [](aap_plugin_info_port_t* p) {
            return (intptr_t) p->context < numIns + numOuts ? AAP_CONTENT_TYPE_AUDIO : AAP_CONTENT_TYPE_MIDI2;
        };
        port.direction = [](aap_plugin_info_port_t* p) {
            auto i = (intptr_t) p->context;
            return i < numIns || i == numIns + numOuts ? AAP_PORT_DIRECTION_INPUT : AAP_PORT_DIRECTION_OUTPUT;
        };
        return port;
    };
    return info;
}
aap_host_plugin_info_extension_t pluginInfoExtension{getPluginInfo};
AndroidAudioPluginHost host{nullptr, [](AndroidAudioPluginHost*, const char* uri) -> void* {
    return !strcmp(uri, AAP_PLUGIN_INFO_EXTENSION_URI) ? &pluginInfoExtension : nullptr;
}, [](AndroidAudioPluginHost*) {}};

aap_buffer_t makeBuffer() {
    aap_buffer_t buffer{};
    buffer.num_frames = [](aap_buffer_t*) -> int32_t { return FRAMES; };
    buffer.num_ports = [](aap_buffer_t*) -> int32_t { return numIns + numOuts + 2; };
    buffer.get_buffer = [](aap_buffer_t*, int32_t index) -> void* {
        return index < numIns + numOuts ? (void*) audio[index].data() : index == numIns + numOuts ? (void*) midiIn.data() : (void*) midiOut.data();
    };
    buffer.get_buffer_size = [](aap_buffer_t*, int32_t index) -> int32_t {
        return index < numIns + numOuts ? FRAMES * (int32_t) sizeof(float) : MIDI_SIZE;
    };
    return buffer;
}

void run(AndroidAudioPlugin* plugin, const ExpectedLayout& expected) {
    std::string name{expected.tag};
    auto ext = (aap_buses_extension_t*) plugin->get_extension(plugin, AAP_BUSES_EXTENSION_URI);
    auto channels = (int32_t) expected.order.size();
    aap_bus_layout_request_t request{};
    for (auto direction : {AAP_PORT_DIRECTION_INPUT, AAP_PORT_DIRECTION_OUTPUT})
        for (int i = 0, n = ext->get_bus_count(ext, plugin, AAP_BUS_KIND_AUDIO, direction); i < n; i++) {
            auto& bus = request.buses[request.count++];
            bus.id = ext->get_bus(ext, plugin, AAP_BUS_KIND_AUDIO, direction, i).id;
            bus.channel_count = i == 0 ? channels : 2;
            strcpy(bus.layout, i == 0 ? expected.tag : "stereo");
        }
    check(ext->apply_layout(ext, plugin, &request), name + ": layout accepted");
    auto out = ext->get_bus(ext, plugin, AAP_BUS_KIND_AUDIO, AAP_PORT_DIRECTION_OUTPUT, 0);
    check(name == out.layout && out.channel_count == channels, name + ": layout reported, got " + out.layout);

    numIns = channels + 2;
    numOuts = channels;
    audio.assign(numIns + numOuts, std::vector<float>(FRAMES));
    auto buffer = makeBuffer();
    plugin->prepare(plugin, 48000, &buffer);
    plugin->activate(plugin);
    for (int ch = 0; ch < channels; ch++)
        std::fill(audio[ch].begin(), audio[ch].end(), (float) expected.order[ch]);
    for (int ch = 0; ch < 2; ch++)
        std::fill(audio[channels + ch].begin(), audio[channels + ch].end(), SIDECHAIN + ch);
    processError.clear();
    plugin->process(plugin, &buffer, FRAMES, 0);
    check(processError.empty(), name + ": " + processError);
    for (int ch = 0; ch < channels; ch++)
        for (auto sample : audio[numIns + ch])
            check(sample == -(float) expected.order[ch], name + ": output channel " + std::to_string(ch));
    plugin->deactivate(plugin);
}

void enabledBuses(AndroidAudioPlugin* plugin) {
    auto ext = (aap_buses_extension_t*) plugin->get_extension(plugin, AAP_BUSES_EXTENSION_URI);
    auto bus = [&](bool isInput, int index) {
        return ext->get_bus(ext, plugin, AAP_BUS_KIND_AUDIO, isInput ? AAP_PORT_DIRECTION_INPUT : AAP_PORT_DIRECTION_OUTPUT, index);
    };
    auto apply = [&](std::vector<std::pair<uint32_t, const char*>> layouts) {
        aap_bus_layout_request_t request{};
        for (auto& [id, tag] : layouts) {
            auto& entry = request.buses[request.count++];
            entry.id = id;
            strcpy(entry.layout, tag);
            entry.channel_count = !strcmp(tag, "mono") ? 1 : !strcmp(tag, "stereo") ? 2 : 6;
        }
        auto describe = [&] {
            std::string ret;
            for (bool isInput : {true, false})
                for (int i = 0; i < (isInput ? 2 : 1); i++)
                    ret += std::string{bus(isInput, i).layout} + (bus(isInput, i).enabled ? "+" : "-");
            return ret;
        };
        auto before = describe();
        auto supported = ext->is_layout_supported(ext, plugin, &request);
        check(describe() == before, "a layout query changes nothing");
        auto applied = ext->apply_layout(ext, plugin, &request);
        check(supported == applied, "a layout query agrees with the result");
        return applied;
    };
    auto in = bus(true, 0).id, out = bus(false, 0).id, side = bus(true, 1).id;
    check(apply({{in, "stereo"}, {out, "stereo"}, {side, "stereo"}}), "initial layout");
    check(bus(true, 1).enabled && (bus(true, 1).flags & AAP_BUS_FLAG_OPTIONAL) && !(bus(true, 0).flags & AAP_BUS_FLAG_OPTIONAL), "the sidechain is optional");

    check(ext->set_bus_enabled(ext, plugin, side, false), "disable the sidechain");
    auto info = bus(true, 1);
    check(!info.enabled && info.channel_count == 2 && !strcmp(info.layout, "stereo"), "a disabled bus reports its layout");
    check(!ext->set_bus_enabled(ext, plugin, 99, true) && !ext->set_bus_enabled(ext, plugin, 0x200, true), "unknown buses");

    check(apply({{side, "mono"}}), "the layout of a disabled bus");
    info = bus(true, 1);
    check(!info.enabled && info.channel_count == 1 && !strcmp(info.layout, "mono"), "it stays disabled with the new layout");
    check(!apply({{in, "5.1"}, {out, "5.1"}, {side, "5.1"}}), "an unsupported layout of the disabled bus");
    check(!apply({{in, "5.1"}}), "an unsupported combination");
    check(bus(true, 0).channel_count == 2 && bus(false, 0).channel_count == 2 && bus(true, 1).channel_count == 1, "a refused request changes nothing");
    check(apply({{in, "5.1"}, {out, "5.1"}}) && bus(true, 0).channel_count == 6 && !bus(true, 1).enabled, "other buses keep theirs");

    check(ext->set_bus_enabled(ext, plugin, side, true), "enable it again");
    info = bus(true, 1);
    check(info.enabled && info.channel_count == 1, "it has the layout set while disabled");
}
}

juce::AudioProcessor* createPluginFilter() { return new Probe(); }

int main() {
    juce::ScopedJuceInitialiser_GUI juceInitialiser;
    auto factory = GetJuceAAPFactory();
    auto plugin = factory->instantiate(factory, "probe", &host);
    try {
        for (auto& expected : expectedLayouts())
            run(plugin, expected);
        enabledBuses(plugin);
        factory->release(factory, plugin);
    } catch (const std::exception& e) {
        fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
    puts("PASS: the wrapper maps each AAP channel to its speaker, for every layout tag, and enables buses without a layout");
    return 0;
}
