// Runs the actual JUCE wrapper against a probe AudioProcessor, which records the playhead that it sees in
// processBlock() as the host sends MIDI Start, Continue and Stop.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>
#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_events/juce_events.h>
#include <aap/android-audio-plugin.h>
#include <aap/ext/midi.h>
#include <aap/ext/plugin-info.h>
#include <cmidi2.h>

extern "C" AndroidAudioPluginFactory* GetJuceAAPFactory();

// aap::PluginHost::getInstanceById() is in libandroidaudioplugin; only the GUI JNI functions use it.
extern "C" void* aapTestNoInstanceById(void*, int) __asm__("__ZN3aap10PluginHost15getInstanceByIdEi");
extern "C" void* aapTestNoInstanceById(void*, int) { abort(); }

namespace {
struct Seen {
    bool playing{false};
    double quarterNotes{-1}, bpm{0};
    int64_t samples{-1};
} seen;

class Probe : public juce::AudioProcessor {
public:
    Probe() : AudioProcessor(BusesProperties().withOutput("Out", juce::AudioChannelSet::mono())) {}
    const juce::String getName() const override { return "Probe"; }
    void prepareToPlay(double, int) override {}
    void releaseResources() override {}
    void processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override {
        buffer.clear();
        auto position = getPlayHead()->getPosition();
        seen = {position->getIsPlaying(), *position->getPpqPosition(), *position->getBpm(), *position->getTimeInSamples()};
    }
    double getTailLengthSeconds() const override { return 0; }
    bool acceptsMidi() const override { return true; }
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
}

juce::AudioProcessor* createPluginFilter() { return new Probe(); }

namespace {
constexpr int32_t AUDIO_OUT = 0, MIDI_IN = 1, MIDI_OUT = 2, PORTS = 3, MIDI_SIZE = 4096;
constexpr int SAMPLE_RATE = 48000;
// At 120 BPM a quarter note is 24000 frames, so a block is 0.02 quarter notes.
int32_t frames = 480;
constexpr double BLOCK = 0.02;
std::vector<float> audio(4096);
std::vector<uint8_t> midiIn(MIDI_SIZE), midiOut(MIDI_SIZE);

void check(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

aap_plugin_info_t getPluginInfo(aap_host_plugin_info_extension_t*, AndroidAudioPluginHost*, const char*) {
    aap_plugin_info_t info{};
    info.get_port_count = [](aap_plugin_info_t*) -> uint32_t { return PORTS; };
    info.get_port = [](aap_plugin_info_t*, uint32_t index) {
        aap_plugin_info_port_t port{};
        port.context = (void*) (intptr_t) index;
        port.content_type = [](aap_plugin_info_port_t* p) {
            return (intptr_t) p->context == AUDIO_OUT ? AAP_CONTENT_TYPE_AUDIO : AAP_CONTENT_TYPE_MIDI2;
        };
        port.direction = [](aap_plugin_info_port_t* p) {
            return (intptr_t) p->context == MIDI_IN ? AAP_PORT_DIRECTION_INPUT : AAP_PORT_DIRECTION_OUTPUT;
        };
        return port;
    };
    return info;
}
aap_host_plugin_info_extension_t pluginInfoExtension{getPluginInfo};
AndroidAudioPluginHost host{nullptr, [](AndroidAudioPluginHost*, const char* uri) -> void* {
    return strcmp(uri, AAP_PLUGIN_INFO_EXTENSION_URI) ? nullptr : &pluginInfoExtension;
}, [](AndroidAudioPluginHost*) {}};

aap_buffer_t makeBuffer() {
    aap_buffer_t buffer{};
    buffer.num_frames = [](aap_buffer_t*) -> int32_t { return frames; };
    buffer.num_ports = [](aap_buffer_t*) -> int32_t { return PORTS; };
    buffer.get_buffer = [](aap_buffer_t*, int32_t index) -> void* {
        return index == AUDIO_OUT ? (void*) audio.data() : index == MIDI_IN ? (void*) midiIn.data() : (void*) midiOut.data();
    };
    buffer.get_buffer_size = [](aap_buffer_t*, int32_t index) -> int32_t {
        return index == AUDIO_OUT ? frames * (int32_t) sizeof(float) : MIDI_SIZE;
    };
    return buffer;
}

uint32_t system(uint8_t status) { return (uint32_t) cmidi2_ump_system_message(0, status, 0, 0); }
const uint32_t START = system(CMIDI2_SYSTEM_STATUS_START), CONTINUE = system(CMIDI2_SYSTEM_STATUS_CONTINUE),
        STOP = system(CMIDI2_SYSTEM_STATUS_STOP), CLOCK = system(CMIDI2_SYSTEM_STATUS_TIMING_CLOCK);
// JR timestamps are in 1/31250 seconds.
uint32_t atFrame(int frame) { return (uint32_t) cmidi2_ump_jr_timestamp_direct((uint16_t) (frame * 31250.0 / SAMPLE_RATE)); }

void process(AndroidAudioPlugin* plugin, const std::vector<uint32_t>& words = {}) {
    auto buffer = makeBuffer();
    auto* header = (AAPMidiBufferHeader*) midiIn.data();
    header->length = (uint32_t) (words.size() * sizeof(uint32_t));
    memcpy(header + 1, words.data(), header->length);
    plugin->process(plugin, &buffer, frames, 0);
}

void checkSeen(bool playing, double quarterNotes, const std::string& message) {
    check(seen.playing == playing && std::abs(seen.quarterNotes - quarterNotes) < 1e-9 &&
          std::abs((double) seen.samples - quarterNotes * 24000) < 1.0,
          message + " (playing: " + std::to_string(seen.playing) + ", quarter notes: " + std::to_string(seen.quarterNotes) +
          ", samples: " + std::to_string(seen.samples) + ")");
}

void run(AndroidAudioPlugin* plugin) {
    auto buffer = makeBuffer();
    plugin->prepare(plugin, SAMPLE_RATE, &buffer);
    plugin->activate(plugin);

    process(plugin);
    process(plugin, {CLOCK});
    process(plugin);
    checkSeen(false, 0, "activate() does not start the transport, and it does not move while stopped");

    process(plugin, {START});
    checkSeen(true, 0, "Start at the first frame applies to that block");
    process(plugin);
    checkSeen(true, BLOCK, "the transport moves while playing");

    process(plugin, {STOP});
    checkSeen(false, 2 * BLOCK, "Stop keeps the position");
    process(plugin);
    checkSeen(false, 2 * BLOCK, "the position does not move after Stop");

    process(plugin, {CONTINUE});
    checkSeen(true, 2 * BLOCK, "Continue resumes from there");
    process(plugin, {START});
    checkSeen(true, 0, "Start rewinds, also while playing");

    // Frame 192 is exactly 125 JR timestamp ticks.
    process(plugin, {atFrame(192), STOP});
    checkSeen(true, BLOCK, "Stop within a block does not apply to its beginning");
    process(plugin);
    checkSeen(false, BLOCK + 192 / 24000.0, "the transport moved until Stop");
    process(plugin, {atFrame(192), START});
    checkSeen(false, BLOCK + 192 / 24000.0, "Start within a block does not apply to its beginning");
    process(plugin);
    checkSeen(true, (frames - 192) / 24000.0, "the transport moved from 0 since Start");

    process(plugin, {STOP, START});
    checkSeen(true, 0, "messages apply in order");

    // 60 BPM from frame 192: a tempo change while playing counts from its frame.
    uint64_t first, second;
    uint32_t tempo[4];
    cmidi2_ump_flex_data_set_tempo_direct(0, 0, 100'000'000, &first, &second);
    cmidi2_ump_write128(tempo, first, second);
    process(plugin, {START, atFrame(192), tempo[0], tempo[1], tempo[2], tempo[3]});
    process(plugin);
    check(seen.playing && seen.bpm == 60 && std::abs(seen.quarterNotes - (192 / 24000.0 + 288 / 48000.0)) < 1e-9 &&
          seen.samples == frames, "the tempo within a block");

    plugin->deactivate(plugin);
    plugin->prepare(plugin, SAMPLE_RATE, &buffer);
    plugin->activate(plugin);
    process(plugin);
    checkSeen(false, 0, "prepare() stops and rewinds the transport");
    plugin->deactivate(plugin);
}
}

int main() {
    juce::ScopedJuceInitialiser_GUI juceInitialiser;
    auto factory = GetJuceAAPFactory();
    auto plugin = factory->instantiate(factory, "probe", &host);
    try {
        run(plugin);
        factory->release(factory, plugin);
    } catch (const std::exception& e) {
        fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
    puts("PASS: the JUCE playhead follows MIDI Start, Continue and Stop, and does not play otherwise");
    return 0;
}
