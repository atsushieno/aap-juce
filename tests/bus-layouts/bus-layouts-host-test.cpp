#include <CoreFoundation/CoreFoundation.h>
// Runs the actual AndroidAudioPluginInstance the way a JUCE host does, and checks which speaker each AAP channel is for.
#include <cstdio>
#include <functional>
#include <list>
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
int32_t aap::ClientPluginSharedMemoryStore::allocateClientBufferPool(const aap_buffer_layout_t& layout, PluginInstance& instance) {
    auto newPool = std::make_unique<BufferPool>();
    newPool->size = layout.pool_size;
    newPool->mapping = mmap(nullptr, layout.pool_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    auto buffer = createPoolBuffer(layout, newPool->mapping, instance);
    installBufferPool(std::move(newPool), std::move(buffer));
    return PLUGIN_MEMORY_ALLOCATOR_SUCCESS;
}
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

struct FakeService {
    enum { MAIN_IN, SIDECHAIN_IN, MAIN_OUT, AUX_OUT, NUM_AUDIO_BUSES };
    aap_buses_layout_snapshot_t layout{};
    std::vector<uint8_t> memory;
    std::vector<int32_t> requests;
    bool refuse{false};
    bool supportsLayouts{true};
    float sidechainSeen{0};

    FakeService() {
        layout.generation = 1;
        layout.flags = AAP_BUSES_LAYOUT_PLUGIN_PROVIDED;
        for (int i = 0; i < NUM_AUDIO_BUSES + 2; i++) {
            auto& bus = layout.buses[layout.count++];
            bool audio = i < NUM_AUDIO_BUSES;
            bus.kind = audio ? AAP_BUS_KIND_AUDIO : AAP_BUS_KIND_EVENT;
            bus.direction = i < MAIN_OUT || i == NUM_AUDIO_BUSES ? AAP_PORT_DIRECTION_INPUT : AAP_PORT_DIRECTION_OUTPUT;
            bus.id = audio ? (uint32_t) i : i == NUM_AUDIO_BUSES ? AAP_BUS_ID_MAIN_EVENT_INPUT : AAP_BUS_ID_MAIN_EVENT_OUTPUT;
            bus.enabled = i != SIDECHAIN_IN;
            bus.flags = i == SIDECHAIN_IN || i == AUX_OUT ? AAP_BUS_FLAG_OPTIONAL : 0;
            if (audio) { strcpy(bus.layout, "stereo"); bus.channel_count = 2; }
            strcpy(bus.name, "Bus");
        }
    }
    void handle(int32_t opcode) {
        int32_t accepted = 1;
        if (opcode == OPCODE_BUSES_GET_LAYOUT) {
            memcpy(memory.data(), &layout, sizeof(layout));
            return;
        }
        if (opcode == OPCODE_BUSES_SET_BUS_ENABLED) {
            aap_bus_enabled_request_t request;
            memcpy(&request, memory.data(), sizeof(request));
            accepted = !refuse;
            if (accepted) { layout.buses[request.id].enabled = request.enabled; layout.generation++; }
        } else if (opcode == OPCODE_BUSES_IS_LAYOUT_SUPPORTED) {
            accepted = supportsLayouts;
        } else if (opcode == OPCODE_BUSES_APPLY_LAYOUT && refuse) {
            accepted = 0;
        } else if (opcode == OPCODE_BUSES_APPLY_LAYOUT) {
            aap_bus_layout_request_t request;
            memcpy(&request, memory.data(), sizeof(request));
            for (int32_t i = 0; i < request.count; i++) {
                auto& bus = layout.buses[request.buses[i].id];
                strcpy(bus.layout, request.buses[i].layout);
                bus.channel_count = request.buses[i].channel_count;
            }
            layout.generation++;
        }
        if (opcode != OPCODE_BUSES_COMMIT_BUFFER_LAYOUT) requests.emplace_back(opcode);
        memcpy(memory.data(), &accepted, sizeof(accepted));
    }
} *service;

struct TestRemote : RemotePluginInstance {
    TestRemote(const PluginInformation* info)
        : RemotePluginInstance(nullptr, xs::AAPXSDefinitionRegistry::getStandardExtensions(), info, &fakeFactory, 8192) {
        check(setupAAPXSInstances([this](const char* uri, AAPXSSerializationContext* serialization) {
            auto& block = strcmp(uri, AAP_BUSES_EXTENSION_URI) ? others.emplace_back() : service->memory;
            block.resize(serialization->data_capacity);
            serialization->data = block.data();
            return true;
        }), "AAPXS setup");
        setIpcExtensionMessageSender([](void*, const char* uri, int32_t, int32_t, int32_t, int32_t opcode,
                                        aapxs_completion_callback callback, void* callbackData, aapxs_error_callback) {
            if (!strcmp(uri, AAP_BUSES_EXTENSION_URI)) service->handle(opcode);
            if (callback) callback(callbackData, &fakePlugin);
            return true;
        });
        setInstanceId(1);
        completeInstantiation();
        configurePorts();
    }
    std::list<std::vector<uint8_t>> others;
};

void enabledBuses() {
    using Set = juce::AudioChannelSet;
    FakeService fake;
    service = &fake;
    fakePlugin.prepare = [](AndroidAudioPlugin*, int32_t, aap_buffer_t*) {};
    fakePlugin.process = [](AndroidAudioPlugin*, aap_buffer_t* buffer, int32_t frames, int64_t) {
        auto channels = buffer->get_audio_channels(buffer, AAP_PORT_DIRECTION_INPUT, 1);
        service->sidechainSeen = channels ? channels[0][0] : 0;
        for (int32_t b = 0; b < 2; b++)
            for (int32_t ch = 0; ch < buffer->get_audio_channel_count(buffer, AAP_PORT_DIRECTION_OUTPUT, b); ch++)
                std::fill_n(buffer->get_audio_channels(buffer, AAP_PORT_DIRECTION_OUTPUT, b)[ch], frames, b == 0 ? 1.0f : 2.0f);
    };
    auto info = makeInfo();
    info.addExtension(PluginExtensionInformation{false, AAP_BUSES_EXTENSION_URI});
    TestRemote native(&info);
    check(native.isBusMode() && native.getNumBuses(AAP_BUS_KIND_AUDIO, AAP_PORT_DIRECTION_INPUT) == 2, "bus mode");
    juceaap::AndroidAudioPluginInstance instance(&native);
    auto side = instance.getBus(true, 1), aux = instance.getBus(false, 1);
    auto process = [&] {
        juce::AudioBuffer<float> buffer{juce::jmax(instance.getTotalNumInputChannels(), instance.getTotalNumOutputChannels()), FRAMES};
        for (int ch = 0; ch < buffer.getNumChannels(); ch++)
            std::fill_n(buffer.getWritePointer(ch), FRAMES, ch < 2 ? 5.0f : 7.0f);
        juce::MidiBuffer midi;
        instance.processBlock(buffer, midi);
        check(buffer.getSample(0, 0) == 1, "main output");
        return buffer;
    };
    auto enabledInPlugin = [&](int bus) { return fake.layout.buses[bus].enabled; };

    check(!side->isEnabled() && !side->isEnabledByDefault() && side->getDefaultLayout() == Set::stereo() && aux->isEnabled(),
          "a disabled AAP bus is a disabled JUCE bus with its layout");
    instance.prepareToPlay(48000, FRAMES);
    check(fake.requests.empty(), "nothing to change");
    process();
    check(fake.sidechainSeen == 0, "no sidechain");

    check(side->enable() && side->isEnabled() && side->getCurrentLayout() == Set::stereo(), "Bus::enable() enables the JUCE bus");
    process();
    instance.prepareToPlay(48000, FRAMES);
    check(enabledInPlugin(FakeService::SIDECHAIN_IN) && fake.requests == std::vector<int32_t>{OPCODE_BUSES_SET_BUS_ENABLED}, "then the plugin follows");
    process();
    check(fake.sidechainSeen == 7, "the plugin gets the sidechain");

    instance.releaseResources();
    check(side->enable(false) && aux->enable(false), "disable both");
    instance.prepareToPlay(48000, FRAMES);
    check(!enabledInPlugin(FakeService::SIDECHAIN_IN) && !enabledInPlugin(FakeService::AUX_OUT), "the plugin follows");
    process();

    fake.refuse = true;
    instance.releaseResources();
    check(instance.enableAllBuses() && side->isEnabled() && aux->isEnabled(), "enable all");
    instance.prepareToPlay(48000, FRAMES);
    check(!enabledInPlugin(FakeService::AUX_OUT), "the plugin refuses");
    check(process().getSample(2, 0) == 0, "the output of a refused bus is silent");
    fake.refuse = false;
    instance.releaseResources();
    instance.prepareToPlay(48000, FRAMES);
    check(process().getSample(2, 0) == 2, "the aux output");

    instance.releaseResources();
    fake.requests.clear();
    auto layouts = instance.getBusesLayout();
    layouts.getChannelSet(true, 0) = layouts.getChannelSet(false, 0) = Set::create5point1();
    layouts.getChannelSet(true, 1) = Set::disabled();
    const auto previous = instance.getBusesLayout();
    fake.supportsLayouts = false;
    check(!instance.setBusesLayout(layouts) && instance.getBusesLayout() == previous, "the plugin does not support the layout");
    fake.supportsLayouts = true;
    instance.prepareToPlay(48000, FRAMES);
    check(fake.requests == std::vector<int32_t>{OPCODE_BUSES_IS_LAYOUT_SUPPORTED}, "nothing to apply");
    check(instance.setBusesLayout(layouts), "layout change");
    check(native.getInstanceState() == PLUGIN_INSTANTIATION_STATE_ACTIVE &&
          !strcmp(fake.layout.buses[FakeService::MAIN_IN].layout, "stereo"), "the plugin keeps its layout until it is prepared");
    process();
    check(instance.setBusesLayout(previous) && instance.setBusesLayout(layouts), "back and forth");
    fake.requests.clear();
    check(side->enable() && side->enable(false), "other buses can change meanwhile");
    check(fake.requests.empty(), "without asking the plugin again");
    fake.refuse = true;
    instance.prepareToPlay(48000, FRAMES);
    check(native.getInstanceState() == PLUGIN_INSTANTIATION_STATE_ACTIVE, "a refused layout does not stop the instance");
    process();
    fake.refuse = false;
    fake.requests.clear();
    instance.releaseResources();
    instance.prepareToPlay(48000, FRAMES);
    check(fake.requests == std::vector<int32_t>{OPCODE_BUSES_APPLY_LAYOUT, OPCODE_BUSES_SET_BUS_ENABLED}, "one layout and one bus request");
    check(!strcmp(fake.layout.buses[FakeService::MAIN_IN].layout, "5.1") && !strcmp(fake.layout.buses[FakeService::SIDECHAIN_IN].layout, "stereo") &&
          !enabledInPlugin(FakeService::SIDECHAIN_IN), "the disabled bus keeps its layout");
    process();

    fake.layout.buses[FakeService::AUX_OUT].enabled = false;
    strcpy(fake.layout.buses[FakeService::AUX_OUT].layout, "mono");
    fake.layout.buses[FakeService::AUX_OUT].channel_count = 1;
    fake.layout.generation++;
    fake.requests.clear();
    native.dispatchBusesChanged(AAP_BUSES_CHANGED_LAYOUT);
    for (int i = 0; i < 10; i++)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, true);
    check(!aux->isEnabled() && aux->getLastEnabledLayout() == Set::mono(), "JUCE follows the plugin");
    check(fake.requests.empty() && native.getInstanceState() == PLUGIN_INSTANTIATION_STATE_ACTIVE, "without asking it to change back");
    process();
}
}

int main() {
    juce::ScopedJuceInitialiser_GUI juceInitialiser;
    try {
        speakers();
        sameChannelCount();
        enabledBuses();
    } catch (const std::exception& e) {
        fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
    puts("PASS: the JUCE host sees each AAP layout, and maps each channel to its speaker, and enables buses");
    return 0;
}
