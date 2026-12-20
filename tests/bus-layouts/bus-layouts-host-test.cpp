// Runs the actual AndroidAudioPluginInstance the way a JUCE host does, and checks which speaker each AAP channel is for.
#include <cstdio>
#include <functional>
#include <memory>
#include "aap_audio_plugin_client/juceaap_audio_plugin_format.h"
#include "aap/core/aapxs/buses-aapxs.h"
#include "aap/core/host/shared-memory-store.h"
#include "layouts.h"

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
constexpr int32_t FRAMES = 64;
constexpr float SIDECHAIN = 1000;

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

// It has a main input, a stereo sidechain, and a main output.
struct FakeInstance : PluginInstance {
    xs::ClientStandardExtensions extensions;
    std::function<void()> onProcess;
    FakeInstance(const PluginInformation* info, const char* tag, int32_t channels) : PluginInstance(info, &fakeFactory, 8192) {
        completeInstantiation();
        aap_buses_layout_snapshot_t layout{};
        auto add = [&](uint32_t id, aap_bus_kind kind, aap_port_direction direction, const char* busLayout, int32_t count) {
            auto& bus = layout.buses[layout.count++];
            bus.id = id; bus.kind = kind; bus.direction = direction; bus.channel_count = count; bus.enabled = true;
            strcpy(bus.name, "Bus");
            strcpy(bus.layout, busLayout);
        };
        add(0, AAP_BUS_KIND_AUDIO, AAP_PORT_DIRECTION_INPUT, tag, channels);
        add(1, AAP_BUS_KIND_AUDIO, AAP_PORT_DIRECTION_INPUT, "stereo", 2);
        add(2, AAP_BUS_KIND_AUDIO, AAP_PORT_DIRECTION_OUTPUT, tag, channels);
        add(AAP_BUS_ID_MAIN_EVENT_INPUT, AAP_BUS_KIND_EVENT, AAP_PORT_DIRECTION_INPUT, "", 0);
        add(AAP_BUS_ID_MAIN_EVENT_OUTPUT, AAP_BUS_KIND_EVENT, AAP_PORT_DIRECTION_OUTPUT, "", 0);
        setupPortsFromBusLayout(layout);
        shared_memory_store = new TestMemory(*this);
    }
    ~FakeInstance() override { releasePlugin(); }
    AndroidAudioPluginHost* getHostFacadeForCompleteInstantiation() override { return &fakeHost; }
    int32_t getInstanceId() override { return 1; }
    void prepare(int, int32_t) override { instantiation_state = PLUGIN_INSTANTIATION_STATE_INACTIVE; }
    void process(int32_t, int32_t) override { onProcess(); }
    void setupAAPXS() override {}
    xs::StandardExtensions& getStandardExtensions() override { return extensions; }
    float* channel(aap_port_direction direction, int32_t bus, int32_t ch) {
        auto b = getAudioPluginBuffer();
        return (float*) b->get_buffer(b, getBus(AAP_BUS_KIND_AUDIO, direction, bus)->getPortIndex(ch));
    }
};

PluginInformation makeInfo() {
    return PluginInformation{false, "test", "Test", "Test", "", "1", "test", "", "", "", "Effect", "", "", ""};
}

// `values[ch]` is the signal of AAP channel `ch`; JUCE has `juceValues` in its own order.
void process(const std::string& name, FakeInstance& native, juceaap::AndroidAudioPluginInstance& instance,
             const std::vector<float>& values, const std::vector<float>& juceValues) {
    auto channels = (int) values.size();
    instance.prepareToPlay(48000, FRAMES);
    native.onProcess = [&] {
        for (int ch = 0; ch < channels; ch++) {
            check(native.channel(AAP_PORT_DIRECTION_INPUT, 0, ch)[FRAMES - 1] == values[ch], name + ": input channel " + std::to_string(ch));
            std::fill_n(native.channel(AAP_PORT_DIRECTION_OUTPUT, 0, ch), FRAMES, -values[ch]);
        }
        for (int ch = 0; ch < 2; ch++)
            check(native.channel(AAP_PORT_DIRECTION_INPUT, 1, ch)[0] == SIDECHAIN + ch, name + ": sidechain");
    };
    juce::AudioBuffer<float> buffer{channels + 2, FRAMES};
    for (int ch = 0; ch < channels + 2; ch++)
        std::fill_n(buffer.getWritePointer(ch), FRAMES, ch < channels ? juceValues[ch] : SIDECHAIN + ch - channels);
    juce::MidiBuffer midi;
    instance.processBlock(buffer, midi);
    for (int ch = 0; ch < channels; ch++)
        check(buffer.getSample(ch, FRAMES - 1) == -juceValues[ch], name + ": output channel " + std::to_string(ch));
}

void speakers() {
    auto info = makeInfo();
    for (auto& expected : expectedLayouts()) {
        FakeInstance native(&info, expected.tag, (int32_t) expected.order.size());
        juceaap::AndroidAudioPluginInstance instance(&native);
        check(instance.getChannelLayoutOfBus(false, 0) == expected.set, std::string{expected.tag} + ": the JUCE bus has the layout");
        std::vector<float> values, juceValues;
        for (auto type : expected.order)
            values.emplace_back((float) type);
        for (int ch = 0; ch < expected.set.size(); ch++)
            juceValues.emplace_back((float) expected.set.getTypeOfChannel(ch));
        process(expected.tag, native, instance, values, juceValues);
    }
}

bool accepts(juceaap::AndroidAudioPluginInstance& instance, const juce::AudioChannelSet& set) {
    auto layouts = instance.getBusesLayout();
    layouts.inputBuses.getReference(0) = layouts.outputBuses.getReference(0) = set;
    return instance.checkBusesLayoutSupported(layouts);
}

void sameChannelCount() {
    using Set = juce::AudioChannelSet;
    auto info = makeInfo();
    std::vector<float> inOrder{1, 2, 3, 4, 5, 6, 7, 8};
    {
        FakeInstance native(&info, "7.1", 8);
        juceaap::AndroidAudioPluginInstance instance(&native);
        check(accepts(instance, Set::create7point1()), "7.1 for 7.1");
        check(!accepts(instance, Set::create7point1SDDS()), "other speakers are not 7.1");
        check(accepts(instance, Set::discreteChannels(8)), "a host without speakers can use 7.1");
        auto layouts = instance.getBusesLayout();
        layouts.inputBuses.getReference(0) = layouts.outputBuses.getReference(0) = Set::discreteChannels(8);
        check(instance.setBusesLayout(layouts), "discrete channels set");
        process("discrete host", native, instance, inOrder, inOrder);
    }
    {
        FakeInstance native(&info, "discrete(8)", 8);
        juceaap::AndroidAudioPluginInstance instance(&native);
        check(instance.getChannelLayoutOfBus(false, 0) == Set::discreteChannels(8), "discrete channels stay discrete");
        check(accepts(instance, Set::create7point1()), "a plugin without speakers takes any");
        process("discrete plugin", native, instance, inOrder, inOrder);
    }
    for (auto tag : {"5.1", "ambisonic(99)", "unknown"}) {
        FakeInstance native(&info, tag, 8);
        juceaap::AndroidAudioPluginInstance instance(&native);
        check(instance.getChannelLayoutOfBus(false, 0) == Set::discreteChannels(8), std::string{tag} + ": a tag that does not match the count is discrete");
    }
}
}

int main() {
    juce::ScopedJuceInitialiser_GUI juceInitialiser;
    try {
        speakers();
        sameChannelCount();
    } catch (const std::exception& e) {
        fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
    puts("PASS: the JUCE host sees each AAP layout, and maps each channel to its speaker");
    return 0;
}
