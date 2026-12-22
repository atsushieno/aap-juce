// Runs the actual AndroidAudioPluginInstance the way a JUCE host does, and checks the MIDI Start, Continue
// and Stop messages that it sends to the plugin as the host's playhead changes.
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
#include "aap_audio_plugin_client/juceaap_audio_plugin_format.h"
#include "aap/core/host/shared-memory-store.h"

using namespace aap;

namespace aap { void aap_parse_plugin_descriptor_into(const char*, const char*, const char*, std::vector<PluginInformation*>&) { std::abort(); } }

// Platform setup that the Android build provides; only the buffers are used here.
AndroidAudioPluginFactory* GetDesktopAudioPluginFactoryClientBridge(aap::PluginClient*) { std::abort(); }
aap::PluginClientSystem* aap::PluginClientSystem::getInstance() { std::abort(); }
bool aap::AbstractPluginBuffer::initialize(int32_t ports, int32_t frames) {
    num_ports = ports;
    num_frames = frames;
    buffers = (void**) calloc(ports, sizeof(void*));
    buffer_sizes = (int32_t*) calloc(ports, sizeof(int32_t));
    return true;
}
int32_t aap::ClientPluginSharedMemoryStore::allocateClientBuffer(size_t, size_t, PluginInstance&, size_t) { std::abort(); }
int32_t aap::ServicePluginSharedMemoryStore::allocateServiceBuffer(std::vector<int32_t>&, size_t, PluginInstance&, size_t) { std::abort(); }
int32_t aap::ClientPluginSharedMemoryStore::allocateClientBufferPool(const aap_buffer_layout_t&, PluginInstance&) { std::abort(); }
std::string aap::ServicePluginSharedMemoryStore::completeServicePoolInitialization(const aap_buffer_layout_t&, int32_t, PluginInstance&) { std::abort(); }

namespace {
void check(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

constexpr int FRAMES = 480;
// At 120 BPM and 48000 Hz.
constexpr double BLOCK = 0.02;

AndroidAudioPlugin fakePlugin{};
AndroidAudioPluginHost fakeHost{};
AndroidAudioPluginFactory fakeFactory{
    [](AndroidAudioPluginFactory*, const char*, AndroidAudioPluginHost*) -> AndroidAudioPlugin* {
        fakePlugin.activate = [](AndroidAudioPlugin*) {};
        fakePlugin.deactivate = [](AndroidAudioPlugin*) {};
        return &fakePlugin;
    },
    [](AndroidAudioPluginFactory*, AndroidAudioPlugin*) {}, nullptr};

struct TestMemory : PluginSharedMemoryStore {
    std::vector<std::vector<uint8_t>> data;
    explicit TestMemory(PluginInstance& instance) {
        port_buffer = std::make_unique<SharedMemoryPluginBuffer>(&instance);
        port_buffer->initialize(instance.getNumPorts(), FRAMES);
        port_buffer->setOwnsMappings(false);
        data.resize(instance.getNumPorts());
        for (int i = 0; i < instance.getNumPorts(); i++) {
            data[i].resize(instance.getPort(i)->getContentType() == AAP_CONTENT_TYPE_AUDIO ? FRAMES * sizeof(float) : 4096);
            port_buffer->setBuffer(i, data[i].data());
            port_buffer->setBufferSize(i, (int32_t) data[i].size());
        }
    }
};

// It has an audio output and the event ports, and records the system messages it receives.
struct RecordingInstance : PluginInstance {
    xs::ClientStandardExtensions extensions;
    std::vector<int> received;
    RecordingInstance(const PluginInformation* info) : PluginInstance(info, &fakeFactory, 8192) {
        completeInstantiation();
        aap_buses_layout_snapshot_t layout{};
        auto add = [&](uint32_t id, aap_bus_kind kind, aap_port_direction direction, const char* busLayout, int32_t count) {
            auto& bus = layout.buses[layout.count++];
            bus.id = id; bus.kind = kind; bus.direction = direction; bus.channel_count = count; bus.enabled = true;
            strcpy(bus.name, "Bus");
            strcpy(bus.layout, busLayout);
        };
        add(0, AAP_BUS_KIND_AUDIO, AAP_PORT_DIRECTION_OUTPUT, "stereo", 2);
        add(AAP_BUS_ID_MAIN_EVENT_INPUT, AAP_BUS_KIND_EVENT, AAP_PORT_DIRECTION_INPUT, "", 0);
        add(AAP_BUS_ID_MAIN_EVENT_OUTPUT, AAP_BUS_KIND_EVENT, AAP_PORT_DIRECTION_OUTPUT, "", 0);
        setupPortsFromBusLayout(layout);
        shared_memory_store = new TestMemory(*this);
    }
    ~RecordingInstance() override { releasePlugin(); }
    AndroidAudioPluginHost* getHostFacadeForCompleteInstantiation() override { return &fakeHost; }
    int32_t getInstanceId() override { return 1; }
    void prepare(int, int32_t) override { instantiation_state = PLUGIN_INSTANTIATION_STATE_INACTIVE; }
    void process(int32_t, int32_t) override {
        auto b = getAudioPluginBuffer();
        auto header = (AAPMidiBufferHeader*) b->get_buffer(b, getMainEventPortIndex(AAP_PORT_DIRECTION_INPUT));
        received.clear();
        CMIDI2_UMP_SEQUENCE_FOREACH((uint8_t*) (header + 1), header->length, iter) {
            auto ump = (cmidi2_ump*) iter;
            check(cmidi2_ump_get_message_type(ump) != CMIDI2_MESSAGE_TYPE_UTILITY, "the messages are at the first frame");
            if (cmidi2_ump_get_message_type(ump) == CMIDI2_MESSAGE_TYPE_SYSTEM)
                received.push_back(cmidi2_ump_get_status_byte(ump));
        }
    }
    void setupAAPXS() override {}
    xs::StandardExtensions& getStandardExtensions() override { return extensions; }
};

struct TestPlayHead : juce::AudioPlayHead {
    PositionInfo position;
    Optional<PositionInfo> getPosition() const override { return position; }
};

void run() {
    PluginInformation info{false, "test", "Test", "Test", "", "1", "test", "", "", "", "Instrument", "", "", ""};
    RecordingInstance native(&info);
    juceaap::AndroidAudioPluginInstance instance(&native);
    TestPlayHead playHead;
    playHead.position.setBpm(120.0);
    instance.setPlayHead(&playHead);

    using Messages = std::vector<int>;
    const Messages none{}, start{CMIDI2_SYSTEM_STATUS_START}, resume{CMIDI2_SYSTEM_STATUS_CONTINUE}, stop{CMIDI2_SYSTEM_STATUS_STOP};
    auto process = [&](bool playing, double quarterNotes, const Messages& expected, const std::string& message) {
        playHead.position.setIsPlaying(playing);
        playHead.position.setPpqPosition(quarterNotes);
        juce::AudioBuffer<float> buffer{2, FRAMES};
        juce::MidiBuffer midi;
        instance.processBlock(buffer, midi);
        check(native.received == expected, message);
    };

    instance.prepareToPlay(48000, FRAMES);
    process(false, 0, none, "nothing is sent for a stopped transport");
    process(true, 0, start, "playing from the beginning is Start");
    process(true, BLOCK, none, "it is sent only once");
    process(false, 2 * BLOCK, stop, "stopping is Stop");
    process(false, 2 * BLOCK, none, "it is sent only once too");
    process(true, 2 * BLOCK, resume, "playing from where it stopped is Continue");
    process(false, 2.5 * BLOCK, stop, "stopping within a block");
    process(true, 2.5 * BLOCK, resume, "playing from within the last block is Continue");
    process(false, 0, stop, "stopping and rewinding");
    process(true, 0, start, "playing from the beginning again is Start");
    process(false, 8, stop, "stopping and relocating");
    process(true, 8, start, "playing from elsewhere is Start");
    // Such hosts go back to where they started when they stop.
    process(true, 8 + BLOCK, none, "playing");
    process(true, 8 + 2 * BLOCK, none, "playing");
    process(false, 8, stop, "stopping, back to where it started");
    process(true, 8, start, "playing from where it started, not from where it stopped, is Start");

    instance.releaseResources();
    instance.prepareToPlay(48000, FRAMES);
    process(true, 8 + BLOCK, start, "the plugin's transport is stopped by prepare(), so it is started again");

    instance.setPlayHead(nullptr);
    process(true, 0, stop, "a host without a playhead does not play");
    process(true, 0, none, "a host without a playhead does not play");
}
}

int main() {
    juce::ScopedJuceInitialiser_GUI juceInitialiser;
    try {
        run();
    } catch (const std::exception& e) {
        fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
    puts("PASS: the host's transport reaches the plugin as MIDI Start, Continue and Stop");
    return 0;
}
