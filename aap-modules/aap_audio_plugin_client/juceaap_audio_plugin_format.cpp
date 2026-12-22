#include "juceaap_audio_plugin_format.h"
#include <sys/mman.h>

#include <cmath>
#include <map>
#include <mutex>
#include <libgen.h>
#include <unistd.h>
#include "cmidi2.h"
#include "juceaap_bus_layouts.h"
#include <aap/ext/parameters.h>
#if ANDROID
#include <android/sharedmem.h>
#include <android/trace.h>
#else
namespace aap {
extern void aap_parse_plugin_descriptor_into(const char* pluginPackageName, const char* pluginLocalName, const char* xmlfile, std::vector<PluginInformation*>& plugins);
}
#endif

using namespace aap;
using namespace juce;

#define AAP_JUCE_LOG_TAG "AAP-JUCE"

namespace juceaap {

// JUCE hosts read latency from getLatencySamples(), which is not virtual, so the plugin's value is
// pushed with setLatencySamples(). Notifications find their instance here, as they may outlive it.
static std::mutex latency_instances_lock{};
static std::map<aap::PluginInstance*, AndroidAudioPluginInstance*> latency_instances{};

static aap_latency_host_extension_t juceaap_host_latency_extension{
        nullptr,
        [](aap_latency_host_extension_t*, AndroidAudioPluginHost* host) {
            AndroidAudioPluginInstance::dispatchLatencyChanged((aap::RemotePluginInstance*) host->context);
        }};

void AndroidAudioPluginInstance::dispatchLatencyChanged(aap::PluginInstance* nativePlugin) {
    std::lock_guard<std::mutex> lock{latency_instances_lock};
    auto entry = latency_instances.find(nativePlugin);
    if (entry == latency_instances.end())
        return;
    entry->second->pending_latency_change = true;
    entry->second->triggerAsyncUpdate();
}

// Not for the audio thread: the query goes through Binder.
void AndroidAudioPluginInstance::updateLatencyFromPlugin() {
    if (!native->getPluginInformation()->hasExtension(AAP_LATENCY_EXTENSION_URI))
        return;
    auto result = native->getStandardExtensions().getLatency();
    if (result.isOk())
        setLatencySamples(result.value > 0 ? result.value : 0);
    else
        aap::a_log_f(AAP_LOG_LEVEL_ERROR, AAP_JUCE_LOG_TAG, "Could not get the plugin latency: %s", result.error.c_str());
}

// The plugin answers from a snapshot that AAP refreshes when the tail changes, so asking each time
// stays current. Realtime callers cannot ask, and they get the last answer instead.
double AndroidAudioPluginInstance::getTailLengthSeconds() const {
    auto result = native->getStandardExtensions().getTailLength();
    if (result.isOk())
        last_tail_length = result.value;
    return last_tail_length;
}

static void fillPluginDescriptionFromNativeCommon(PluginDescription &description,
                                            const aap::PluginInformation &src) {
    description.descriptiveName = src.getDisplayName();
    description.name = src.getDisplayName();
    description.pluginFormatName = "AAP";

    description.category.clear();
    description.category += juce::String(src.getPrimaryCategory());

    description.manufacturerName = src.getDeveloperName();

    description.version = src.getVersion();
    // JUCE plugin identifier is "PluginID" in AAP (not "identifier_string").
    description.fileOrIdentifier = src.getPluginID();
    // So far this is as hacky as AudioUnit implementation.
    description.lastFileModTime = Time();
    description.lastInfoUpdateTime = Time(src.getLastInfoUpdateTime());
#if JUCEAAP_USE_UNIQUE_ID
    description.uniqueId = String(src.getPluginID()).hashCode();
#else
    description.uid = String(src.getPluginID()).hashCode();
#endif
    description.isInstrument = src.isInstrument();
    description.hasSharedContainer = false; //src.hasSharedContainer();
}

static void fillPluginDescriptionFromNativeInstance(PluginDescription &description, aap::PluginInstance *native) {
    const auto src = *native->getPluginInformation();
    fillPluginDescriptionFromNativeCommon(description, src);

    for (int b = 0, n = native->getNumBuses(AAP_BUS_KIND_AUDIO, AAP_PORT_DIRECTION_INPUT); b < n; b++)
        description.numInputChannels += native->getBus(AAP_BUS_KIND_AUDIO, AAP_PORT_DIRECTION_INPUT, b)->getChannelCount();
    for (int b = 0, n = native->getNumBuses(AAP_BUS_KIND_AUDIO, AAP_PORT_DIRECTION_OUTPUT); b < n; b++)
        description.numOutputChannels += native->getBus(AAP_BUS_KIND_AUDIO, AAP_PORT_DIRECTION_OUTPUT, b)->getChannelCount();
}

namespace {
constexpr size_t flexDataWords = 4;

uint32_t encodeTempo(double bpm) {
    if (!std::isfinite(bpm) || bpm <= 0.0)
        return 0;
    const auto duration = std::round(6'000'000'000.0 / bpm); // 10 ns per quarter note.
    return duration >= 1.0 && duration <= UINT32_MAX ? static_cast<uint32_t>(duration) : 0;
}

uint16_t encodeMeter(int numerator, int denominator) {
    if (numerator <= 0 || numerator > UINT8_MAX || denominator <= 0 ||
        (denominator & (denominator - 1)) != 0)
        return 0;
    int denominatorPower = 0;
    while (denominator > 1) {
        denominator >>= 1;
        ++denominatorPower;
    }
    return static_cast<uint16_t>((numerator << 8) | denominatorPower);
}

void writeTempo(uint32_t* words, uint32_t duration) {
    uint64_t first, second;
    cmidi2_ump_flex_data_set_tempo_direct(0, 0, duration, &first, &second);
    cmidi2_ump_write128(words, first, second);
}

void writeMeter(uint32_t* words, uint16_t meter, uint8_t thirtySecondNotes) {
    uint64_t first, second;
    cmidi2_ump_flex_data_set_time_signature(0, 0, meter >> 8, meter & 0xff, thirtySecondNotes,
                                          &first, &second);
    cmidi2_ump_write128(words, first, second);
}

struct UmpInputWriter {
    uint32_t* next;
    size_t wordsAvailable;
    uint64_t lastTimestamp{0};

    // Reserve all timestamp and event words together so a full buffer never leaves a partial event.
    uint32_t* reserve(size_t eventWords, uint64_t timestamp) {
        const auto delta = std::max(timestamp, lastTimestamp) - lastTimestamp;
        const auto timestampWords = delta / UINT16_MAX + (delta % UINT16_MAX != 0);
        if (timestampWords + eventWords > wordsAvailable)
            return nullptr;

        auto ticksLeft = delta;
        while (ticksLeft != 0) {
            const auto ticks = static_cast<uint16_t>(std::min<uint64_t>(ticksLeft, UINT16_MAX));
            *next++ = cmidi2_ump_jr_timestamp_direct(ticks);
            ticksLeft -= ticks;
        }
        lastTimestamp += delta;
        auto* event = next;
        next += eventWords;
        wordsAvailable -= timestampWords + eventWords;
        return event;
    }
};

void writeTimingMetaEvent(UmpInputWriter& writer, const uint8_t* data, int size, uint64_t timestamp) {
    if (size < 3 || (data[1] != CMIDI2_META_TEMPO && data[1] != CMIDI2_META_TIME_SIGNATURE))
        return;

    // These two meta events have short payloads. A longer encoding of their size can only
    // have leading zero groups in the variable-length length field.
    int payloadOffset = 2;
    while (payloadOffset < std::min(size, 5) && data[payloadOffset] == 0x80)
        ++payloadOffset;
    if (payloadOffset == size)
        return;
    const auto payloadSize = data[payloadOffset++];
    if (payloadSize > size - payloadOffset)
        return;
    const auto* payload = data + payloadOffset;

    if (data[1] == CMIDI2_META_TEMPO && payloadSize == 3) {
        const auto micros = (uint32_t{payload[0]} << 16) | (uint32_t{payload[1]} << 8) | payload[2];
        if (micros == 0)
            return;
        if (auto* event = writer.reserve(flexDataWords, timestamp))
            writeTempo(event, micros * 100);
    } else if (data[1] == CMIDI2_META_TIME_SIGNATURE && payloadSize == 4) {
        if (payload[0] == 0 || payload[1] >= 31)
            return;
        if (auto* event = writer.reserve(flexDataWords, timestamp))
            writeMeter(event, static_cast<uint16_t>((payload[0] << 8) | payload[1]), payload[3]);
    }
}
} // namespace

// Channels are reordered only where both sides agree on the speakers; otherwise they are kept as is.
void AndroidAudioPluginInstance::updateChannelOrders() {
    for (bool isInput : {true, false}) {
        auto direction = isInput ? AAP_PORT_DIRECTION_INPUT : AAP_PORT_DIRECTION_OUTPUT;
        auto& orders = channel_orders[isInput ? 0 : 1];
        orders.clear();
        for (int b = 0, n = std::min(native->getNumBuses(AAP_BUS_KIND_AUDIO, direction), getBusCount(isInput)); b < n; b++) {
            auto set = getBus(isInput, b)->getCurrentLayout();
            auto matches = toAAPBusLayout(set) == native->getBus(AAP_BUS_KIND_AUDIO, direction, b)->getLayout();
            orders.emplace_back(matches ? getJuceChannelsInAAPOrder(set) : std::vector<int>{});
        }
    }
}

int AndroidAudioPluginInstance::toJuceChannel(bool isInput, int bus, int aapChannel) const {
    auto& orders = channel_orders[isInput ? 0 : 1];
    return (size_t) bus < orders.size() && (size_t) aapChannel < orders[bus].size() ? orders[bus][aapChannel] : aapChannel;
}

void AndroidAudioPluginInstance::preProcessBuffers(AudioBuffer<float> &audioBuffer,
                                                        MidiBuffer &midiMessages) {
    // FIXME: RT lock

    auto *buffer = native->getAudioPluginBuffer();

    // JUCE buses mirror the AAP audio buses (see createJuceBuses()).
    // Channels that JUCE does not feed (e.g. a bus disabled only on the JUCE side) get silence.
    for (int b = 0, nb = native->getNumBuses(AAP_BUS_KIND_AUDIO, AAP_PORT_DIRECTION_INPUT); b < nb; b++) {
        auto bus = native->getBus(AAP_BUS_KIND_AUDIO, AAP_PORT_DIRECTION_INPUT, b);
        auto juceChannels = b < getBusCount(true) ? getChannelCountOfBus(true, b) : 0;
        for (int ch = 0, nc = bus->getChannelCount(); ch < nc; ch++) {
            auto dst = buffer->get_buffer(buffer, bus->getPortIndex(ch));
            auto juceChannel = ch < juceChannels ? getChannelIndexInProcessBlockBuffer(true, b, toJuceChannel(true, b, ch)) : -1;
            if (juceChannel >= 0 && juceChannel < audioBuffer.getNumChannels())
                memcpy(dst, (void *) audioBuffer.getReadPointer(juceChannel), audioBuffer.getNumSamples() * sizeof(float));
            else
                memset(dst, 0, audioBuffer.getNumSamples() * sizeof(float));
        }
    }

    if (aap_midi_in_port >= 0) {
        const auto capacity = buffer->get_buffer_size(buffer, aap_midi_in_port);
        auto* header = static_cast<AAPMidiBufferHeader*>(buffer->get_buffer(buffer, aap_midi_in_port));
        if (!header || capacity < static_cast<int32_t>(sizeof(AAPMidiBufferHeader)))
            return;

        const auto wordCapacity = (capacity - sizeof(AAPMidiBufferHeader)) / sizeof(uint32_t);
        auto* words = reinterpret_cast<uint32_t*>(header + 1);
        const auto existingWords = std::min(wordCapacity, header->length / sizeof(uint32_t));
        size_t usedWords = 0;
        uint64_t existingTimestamp = 0;
        // Keep any input already supplied and stop at the last complete UMP.
        while (usedWords < existingWords) {
            auto* packet = words + usedWords;
            const auto packetWords = cmidi2_ump_get_message_size_bytes(packet) / sizeof(uint32_t);
            if (packetWords > existingWords - usedWords)
                break;
            if (cmidi2_ump_get_message_type(packet) == CMIDI2_MESSAGE_TYPE_UTILITY &&
                cmidi2_ump_get_status_code(packet) == CMIDI2_UTILITY_STATUS_JR_TIMESTAMP)
                existingTimestamp += cmidi2_ump_get_jr_timestamp_timestamp(packet);
            usedWords += packetWords;
        }

        uint32_t tempo = 0;
        uint16_t meter = 0;
        bool playing = false;
        double quarterNotes = -1.0, quarterNotesPerSecond = 2.0;
        if (auto* playhead = getPlayHead()) {
#if JUCEAAP_HAVE_AUDIO_PLAYHEAD_NEW_POSITION_INFO
            if (auto position = playhead->getPosition()) {
                if (auto bpm = position->getBpm()) {
                    tempo = encodeTempo(*bpm);
                    quarterNotesPerSecond = *bpm / 60.0;
                }
                if (auto signature = position->getTimeSignature())
                    meter = encodeMeter(signature->numerator, signature->denominator);
                playing = position->getIsPlaying();
                quarterNotes = position->getPpqPosition().orFallback(-1.0);
            }
#else
            AudioPlayHead::CurrentPositionInfo position;
            if (playhead->getCurrentPosition(position)) {
                tempo = encodeTempo(position.bpm);
                quarterNotesPerSecond = position.bpm / 60.0;
                meter = encodeMeter(position.timeSigNumerator, position.timeSigDenominator);
                playing = position.isPlaying;
                quarterNotes = position.ppqPosition;
            }
#endif
        }

        // Playhead information describes the start of the block, before timestamped MIDI events.
        uint32_t playheadWords[2 * flexDataWords + 1];
        UmpInputWriter playheadWriter{playheadWords, wordCapacity - usedWords};
        if (tempo == 0) {
            sent_playhead_tempo = 0;
        } else if (tempo != sent_playhead_tempo) {
            if (auto* event = playheadWriter.reserve(flexDataWords, 0)) {
                writeTempo(event, tempo);
                sent_playhead_tempo = tempo;
            }
        }
        if (meter == 0) {
            sent_playhead_meter = 0;
        } else if (meter != sent_playhead_meter) {
            if (auto* event = playheadWriter.reserve(flexDataWords, 0)) {
                writeMeter(event, meter, 8); // Eight thirty-second notes in a quarter note.
                sent_playhead_meter = meter;
            }
        }
        if (playing != sent_playhead_playing) {
            // Start rewinds the plugin's playhead, so resuming from where the playback stopped is Continue.
            // (The host may stop within a block, or go back to where it started when it stops.)
            // These messages do not tell the position: the plugin does not know if the transport was relocated.
            constexpr double tolerance = 1e-3;
            const bool resuming = quarterNotes > 0.0 && last_played_to >= 0.0 &&
                    quarterNotes >= last_played_from - tolerance && quarterNotes <= last_played_to + tolerance;
            const auto status = !playing ? CMIDI2_SYSTEM_STATUS_STOP
                    : resuming ? CMIDI2_SYSTEM_STATUS_CONTINUE : CMIDI2_SYSTEM_STATUS_START;
            if (auto* event = playheadWriter.reserve(1, 0)) {
                *event = cmidi2_ump_system_message(0, status, 0, 0);
                sent_playhead_playing = playing;
            }
        }
        if (playing) {
            last_played_from = quarterNotes;
            last_played_to = quarterNotes < 0.0 || sample_rate <= 0 ? -1.0
                    : quarterNotes + quarterNotesPerSecond * audioBuffer.getNumSamples() / sample_rate;
        }
        const auto playheadWordCount = playheadWriter.next - playheadWords;
        if (playheadWordCount != 0) {
            memmove(words + playheadWordCount, words, usedWords * sizeof(uint32_t));
            memcpy(words, playheadWords, playheadWordCount * sizeof(uint32_t));
            usedWords += playheadWordCount;
        }

        UmpInputWriter writer{words + usedWords, wordCapacity - usedWords, existingTimestamp};
        MidiBuffer::Iterator iter{midiMessages};
        const uint8_t* data = nullptr;
        int size = 0;
        int samplePosition = 0;
        while (iter.getNextEvent(data, size, samplePosition)) {
            if (size == 0)
                continue;
            const auto scaledPosition = static_cast<uint64_t>(std::max(0, samplePosition)) *
                                        CMIDI2_JR_TIMESTAMP_TICKS_PER_SECOND;
            // Round up to the next JR tick so sub-tick events do not move to frame zero.
            const auto timestamp = sample_rate > 0 ? (scaledPosition + sample_rate - 1) / sample_rate : 0;
            if (data[0] == 0xff && size > 1) {
                writeTimingMetaEvent(writer, data, size, timestamp);
            } else if (data[0] == 0xf0) {
                if (size < 2 || data[size - 1] != 0xf7)
                    continue;
                const auto payloadSize = static_cast<size_t>(size - 2);
                const auto packets = cmidi2_ump_sysex7_get_num_packets(payloadSize);
                if (auto* event = writer.reserve(packets * 2, timestamp)) {
                    for (size_t p = 0; p < packets; ++p) {
                        auto packet = cmidi2_ump_sysex7_get_packet_of(0, payloadSize, data, static_cast<int32_t>(p));
                        cmidi2_ump_write64(event + 2 * p, packet);
                    }
                }
            } else if (auto* event = writer.reserve(1, timestamp)) {
                const auto byte2 = size > 1 ? data[1] : 0;
                const auto byte3 = size > 2 ? data[2] : 0;
                *event = data[0] < 0xf0
                        ? cmidi2_ump_midi1_message(0, data[0], data[0] & 0x0f, byte2, byte3)
                        : cmidi2_ump_system_message(0, data[0], byte2, byte3);
            }
        }
        header->length = static_cast<uint32_t>((writer.next - words) * sizeof(uint32_t));
        header->time_options = 0;
        for (auto& reserved : header->reserved)
            reserved = 0;
    }

    // FIXME: RT unlock
}

void AndroidAudioPluginInstance::postProcessBuffers(AudioBuffer<float> &audioBuffer, MidiBuffer &midiMessages) {
    // FIXME: RT lock

    auto *buffer = native->getAudioPluginBuffer();

    for (int b = 0, nb = std::min(native->getNumBuses(AAP_BUS_KIND_AUDIO, AAP_PORT_DIRECTION_OUTPUT), getBusCount(false)); b < nb; b++) {
        auto bus = native->getBus(AAP_BUS_KIND_AUDIO, AAP_PORT_DIRECTION_OUTPUT, b);
        for (int ch = 0, nc = getChannelCountOfBus(false, b); ch < nc; ch++) {
            auto juceChannel = getChannelIndexInProcessBlockBuffer(false, b, toJuceChannel(false, b, ch));
            if (juceChannel >= audioBuffer.getNumChannels())
                continue;
            if (ch < bus->getChannelCount())
                memcpy((void *) audioBuffer.getWritePointer(juceChannel), buffer->get_buffer(buffer, bus->getPortIndex(ch)),
                       audioBuffer.getNumSamples() * sizeof(float));
            else
                audioBuffer.clear(juceChannel, 0, audioBuffer.getNumSamples());
        }
    }

    if (aap_midi_out_port >= 0) {
        auto mbh = (AAPMidiBufferHeader*) buffer->get_buffer(buffer, aap_midi_out_port);
        mbh->length = 0;
        auto ump = (cmidi2_ump*) (mbh + 1);
        cmidi2_midi_conversion_context context;
        cmidi2_midi_conversion_context_initialize(&context);
        context.ump = ump;
        context.ump_num_bytes = mbh->length;
        context.midi1 = midi_output_store;
        // FIXME: in the future we support sample accurate outputs
        context.skip_delta_time = false;
        cmidi2_convert_ump_to_midi1(&context);
        for (uint32_t midi1At = 0; midi1At < context.midi1_num_bytes; ) {
            size_t size = cmidi2_midi1_get_message_size(midi_output_store + midi1At, context.midi1_num_bytes - midi1At);
            midiMessages.addEvent(midi_output_store + midi1At, (int) size, 0);
            midi1At += size;
        }
    }

    // clean up room for the next JUCE parameter changes cycle
    if (aap_midi_in_port >= 0 &&
        buffer->get_buffer_size(buffer, aap_midi_in_port) >= static_cast<int32_t>(sizeof(AAPMidiBufferHeader))) {
        if (auto* header = static_cast<AAPMidiBufferHeader*>(buffer->get_buffer(buffer, aap_midi_in_port)))
            header->length = 0;
    }

    // FIXME: RT unlock
}

static juce::AudioChannelSet toJuceChannelSet(const aap::BusInformation* bus) {
    auto count = bus->getLayoutChannelCount();
    auto set = fromAAPBusLayout(bus->getLayout(), count);
    return set.size() == count ? set : juce::AudioChannelSet::discreteChannels(count);
}

// Each AAP audio bus becomes a JUCE bus, in the same order.
juce::AudioProcessor::BusesProperties AndroidAudioPluginInstance::createJuceBuses(aap::PluginInstance* native) {
    juce::AudioProcessor::BusesProperties ret{};
    for (auto direction : {AAP_PORT_DIRECTION_INPUT, AAP_PORT_DIRECTION_OUTPUT}) {
        for (int b = 0, n = native->getNumBuses(AAP_BUS_KIND_AUDIO, direction); b < n; b++) {
            auto bus = native->getBus(AAP_BUS_KIND_AUDIO, direction, b);
            ret.addBus(direction == AAP_PORT_DIRECTION_INPUT, bus->getName(), toJuceChannelSet(bus), bus->isEnabled());
        }
    }
    return ret;
}

static bool hasSameLayout(const juce::AudioChannelSet& requested, const aap::BusInformation* bus) {
    auto set = toJuceChannelSet(bus);
    return requested.size() == set.size() && (requested == set || requested.isDiscreteLayout() || set.isDiscreteLayout());
}

void AndroidAudioPluginInstance::syncEnabledBuses() {
    auto remote = dynamic_cast<aap::RemotePluginInstance*>(native);
    if (!remote)
        return;
    for (bool isInput : {true, false}) {
        auto direction = isInput ? AAP_PORT_DIRECTION_INPUT : AAP_PORT_DIRECTION_OUTPUT;
        for (int b = 0; b < std::min(native->getNumBuses(AAP_BUS_KIND_AUDIO, direction), getBusCount(isInput)); b++) {
            auto bus = native->getBus(AAP_BUS_KIND_AUDIO, direction, b);
            const bool enabled = getBus(isInput, b)->isEnabled();
            if (bus->isEnabled() == enabled || (!enabled && !(bus->getFlags() & AAP_BUS_FLAG_OPTIONAL)))
                continue;
            if (remote->getInstanceState() == aap::PLUGIN_INSTANTIATION_STATE_ACTIVE)
                remote->deactivate();
            auto error = remote->setBusEnabled(bus->getId(), enabled);
            if (!error.empty())
                aap::a_log_f(AAP_LOG_LEVEL_WARN, AAP_JUCE_LOG_TAG, "Bus %d (%s) was not %s: %s", b,
                             isInput ? "input" : "output", enabled ? "enabled" : "disabled", error.c_str());
        }
    }
}

// Each JUCE bus has the layout of its AAP bus, or is disabled only on the JUCE side. If either of
// them assigns no speakers, then the same channel count is enough.
bool AndroidAudioPluginInstance::matchesPluginBusLayout(const BusesLayout& layouts) const {
    for (bool isInput : {true, false}) {
        auto& sets = isInput ? layouts.inputBuses : layouts.outputBuses;
        auto direction = isInput ? AAP_PORT_DIRECTION_INPUT : AAP_PORT_DIRECTION_OUTPUT;
        if (sets.size() != native->getNumBuses(AAP_BUS_KIND_AUDIO, direction))
            return false;
        for (int b = 0; b < sets.size(); b++) {
            if (!sets[b].isDisabled() && !hasSameLayout(sets[b], native->getBus(AAP_BUS_KIND_AUDIO, direction, b)))
                return false;
        }
    }
    return true;
}

bool AndroidAudioPluginInstance::matchesCurrentBusLayout(const BusesLayout& layouts) const {
    for (bool isInput : {true, false}) {
        auto& sets = isInput ? layouts.inputBuses : layouts.outputBuses;
        if (sets.size() != getBusCount(isInput))
            return false;
        for (int b = 0; b < sets.size(); b++) {
            if (!sets[b].isDisabled() && sets[b] != getBus(isInput, b)->getLastEnabledLayout())
                return false;
        }
    }
    return true;
}

bool AndroidAudioPluginInstance::createLayoutRequest(const BusesLayout& layouts, aap_bus_layout_request_t& request) const {
    request = {};
    for (bool isInput : {true, false}) {
        auto& sets = isInput ? layouts.inputBuses : layouts.outputBuses;
        auto direction = isInput ? AAP_PORT_DIRECTION_INPUT : AAP_PORT_DIRECTION_OUTPUT;
        if (sets.size() != native->getNumBuses(AAP_BUS_KIND_AUDIO, direction))
            return false;
        for (int b = 0; b < sets.size() && request.count < AAP_MAX_BUSES; b++) {
            auto aapBus = native->getBus(AAP_BUS_KIND_AUDIO, direction, b);
            if (sets[b].isDisabled() || hasSameLayout(sets[b], aapBus))
                continue;
            auto& bus = request.buses[request.count++];
            bus.id = aapBus->getId();
            bus.channel_count = sets[b].size();
            strncpy(bus.layout, toAAPBusLayout(sets[b]).c_str(), AAP_MAX_BUS_LAYOUT_CHARS - 1);
        }
    }
    return true;
}

// JUCE may change layouts without canApplyBusesLayout() (e.g. setPlayConfigDetails()), so
// only those that need no change on the plugin side are supported here.
bool AndroidAudioPluginInstance::isBusesLayoutSupported(const BusesLayout& layouts) const {
    return adopting_plugin_layout || matchesPluginBusLayout(layouts) || matchesCurrentBusLayout(layouts);
}

// The AAP plugin accepts or rejects a whole layout atomically, so it is only queried here: JUCE
// changes its buses right after this check succeeds. The plugin follows in prepareToPlay().
bool AndroidAudioPluginInstance::canApplyBusesLayout(const BusesLayout& layouts) const {
    if (layouts == getBusesLayout() || isBusesLayoutSupported(layouts))
        return true;
    auto remote = dynamic_cast<aap::RemotePluginInstance*>(native);
    if (!remote)
        return false;
    aap_bus_layout_request_t request{};
    if (!createLayoutRequest(layouts, request))
        return false;
    const bool wasActive = remote->getInstanceState() == aap::PLUGIN_INSTANTIATION_STATE_ACTIVE;
    if (wasActive)
        remote->deactivate();
    auto supported = remote->isBusLayoutSupported(request);
    if (wasActive)
        remote->activate();
    if (!supported.isOk())
        aap::a_log_f(AAP_LOG_LEVEL_WARN, AAP_JUCE_LOG_TAG, "Could not query the bus layout: %s", supported.error.c_str());
    return supported.isOk() && supported.value;
}

void AndroidAudioPluginInstance::syncBusLayouts() {
    auto remote = dynamic_cast<aap::RemotePluginInstance*>(native);
    const auto layouts = getBusesLayout();
    aap_bus_layout_request_t request{};
    if (!remote || matchesPluginBusLayout(layouts) || !createLayoutRequest(layouts, request))
        return;
    if (remote->getInstanceState() == aap::PLUGIN_INSTANTIATION_STATE_ACTIVE)
        remote->deactivate();
    auto error = remote->applyBusLayout(request);
    if (!error.empty())
        aap::a_log_f(AAP_LOG_LEVEL_ERROR, AAP_JUCE_LOG_TAG, "The bus layout was not applied: %s", error.c_str());
}

bool AndroidAudioPluginInstance::canApplyBusCountChange(bool isInput, bool isAdding, BusProperties& outProperties) {
    if (!adopting_plugin_layout)
        return false;
    if (isAdding) {
        auto bus = native->getBus(AAP_BUS_KIND_AUDIO, isInput ? AAP_PORT_DIRECTION_INPUT : AAP_PORT_DIRECTION_OUTPUT,
                                  getBusCount(isInput));
        if (!bus)
            return false;
        outProperties = {bus->getName(), toJuceChannelSet(bus), bus->isEnabled()};
    }
    return true;
}

// Makes the JUCE buses follow the AAP audio buses again (see createJuceBuses()).
void AndroidAudioPluginInstance::adoptPluginBusLayout() {
    adopting_plugin_layout = true;
    BusesLayout layouts;
    for (bool isInput : {true, false}) {
        auto direction = isInput ? AAP_PORT_DIRECTION_INPUT : AAP_PORT_DIRECTION_OUTPUT;
        auto count = native->getNumBuses(AAP_BUS_KIND_AUDIO, direction);
        while (getBusCount(isInput) < count && addBus(isInput)) {}
        while (getBusCount(isInput) > count && removeBus(isInput)) {}
        if (getBusCount(isInput) != count) {
            aap::a_log_f(AAP_LOG_LEVEL_WARN, AAP_JUCE_LOG_TAG, "Could not follow the plugin bus count");
            adopting_plugin_layout = false;
            return;
        }
        for (int b = 0; b < count; b++) {
            auto bus = native->getBus(AAP_BUS_KIND_AUDIO, direction, b);
            (isInput ? layouts.inputBuses : layouts.outputBuses).add(bus->isEnabled() ? toJuceChannelSet(bus) : juce::AudioChannelSet::disabled());
        }
    }
    if (!setBusesLayout(layouts))
        aap::a_log_f(AAP_LOG_LEVEL_WARN, AAP_JUCE_LOG_TAG, "Could not follow the plugin bus layout");
    for (bool isInput : {true, false})
        for (int b = 0, n = getBusCount(isInput); b < n; b++)
            if (!getBus(isInput, b)->isEnabled())
                getBus(isInput, b)->setCurrentLayoutWithoutEnabling(toJuceChannelSet(
                        native->getBus(AAP_BUS_KIND_AUDIO, isInput ? AAP_PORT_DIRECTION_INPUT : AAP_PORT_DIRECTION_OUTPUT, b)));
    adopting_plugin_layout = false;
}

// Like JUCE VST3 hosting does for restartComponent(kIoChanged): on the message thread, the
// instance is released, follows the new bus layout, and is prepared again if it was active.
void AndroidAudioPluginInstance::handleAsyncUpdate() {
    if (pending_latency_change.exchange(false))
        updateLatencyFromPlugin();
    auto flags = pending_bus_changes.exchange(0);
    auto remote = dynamic_cast<aap::RemotePluginInstance*>(native);
    if (!(flags & AAP_BUSES_CHANGED_LAYOUT) || !remote)
        return;
    suspendProcessing(true);
    bool wasActive = remote->getInstanceState() == aap::PLUGIN_INSTANTIATION_STATE_ACTIVE;
    releaseResources();
    auto error = remote->refreshBusLayout();
    if (error.empty()) {
        adoptPluginBusLayout();
        if (wasActive && sample_rate > 0 && block_size > 0)
            prepareToPlay(sample_rate, block_size);
    } else
        aap::a_log_f(AAP_LOG_LEVEL_ERROR, AAP_JUCE_LOG_TAG, "Failed to refresh the bus layout: %s", error.c_str());
    suspendProcessing(false);
    updateHostDisplay();
}

AndroidAudioPluginInstance::AndroidAudioPluginInstance(aap::PluginInstance* nativePlugin)
        : juce::AudioPluginInstance(createJuceBuses(nativePlugin)), native(nativePlugin),
          sample_rate(-1) {

    // It is super awkward, but plugin parameter definition does not exist in juce::PluginInformation.
    // Only AudioProcessor.addParameter() works. So we handle them here.
    for (int i = 0; i < nativePlugin->getNumParameters(); i++) {
        auto para = nativePlugin->getParameter(i);
#if JUCEAAP_HOSTED_PARAMETER
        addHostedParameter(std::unique_ptr<AndroidAudioPluginParameter>(new AndroidAudioPluginParameter(i, this, para)));
#else
        addParameter(new AndroidAudioPluginParameter(i, this, para));
#endif
    }

    if (auto remote = dynamic_cast<aap::RemotePluginInstance*>(nativePlugin))
        remote->setBusesChangedHandler([this](uint32_t flags) {
            pending_bus_changes |= flags;
            triggerAsyncUpdate();
        });

    if (nativePlugin->getPluginInformation()->hasExtension(AAP_LATENCY_EXTENSION_URI)) {
        {
            std::lock_guard<std::mutex> lock{latency_instances_lock};
            latency_instances[nativePlugin] = this;
        }
        // The hook captures no instance, so it stays safe after this instance is gone.
        if (auto remote = dynamic_cast<aap::RemotePluginInstance*>(nativePlugin)) {
            auto previous = remote->getHostExtension;
            remote->getHostExtension = [previous](aap::RemotePluginInstance* instance, uint8_t urid, const char* uri) -> void* {
                if (uri && !strcmp(uri, AAP_LATENCY_EXTENSION_URI))
                    return &juceaap_host_latency_extension;
                return previous ? previous(instance, urid, uri) : nullptr;
            };
        }
    }
}

void AndroidAudioPluginParameter::valueChanged(float newValue) {
    instance->parameterValueChanged(this, newValue);
}

bool AndroidAudioPluginInstance::parameterValueChanged(AndroidAudioPluginParameter* parameter, float newValue)
{
    int i = parameter->getAAPParameterId();

    if(getNumParameters() <= i)
        return false; // too early to reach here.

    // In AAP V2 protocol, parameters are sent over MIDI2 port as UMP.
    int32_t paramId = parameter->getAAPParameterId();
    if (paramId > UINT16_MAX) {
        aap::a_log_f(AAP_LOG_LEVEL_ERROR, AAP_JUCE_LOG_TAG,
                     "Unsupported attempt to set parameter index %d which is > %d", paramId,
                     UINT16_MAX);
        return false;
    }

    uint32_t message[4];
    auto transportValue = aapParameterPlainToTransportUint32(parameter->impl->getMinimumValue(),
                                                             parameter->impl->getMaximumValue(),
                                                             newValue);
    aapMidi2ParameterSysex8(message, message + 1, message + 2, message + 3, 0, 0, 0, 0, (uint16_t) paramId, transportValue);

    return native->tryAddEventUmpInput(message, sizeof(message));
}

// AAP accepts a mode change after prepare() and before activate(), which is where this runs.
// JUCE hosts can call setNonRealtime() at any time, so it applies at the next prepareToPlay().
void AndroidAudioPluginInstance::applyOfflineMode() {
    const bool offline = isNonRealtime();
    if (offline == offline_mode_applied ||
        !native->getPluginInformation()->hasExtension(AAP_OFFLINE_RENDERING_EXTENSION_URI))
        return;
    if (offline && native->getStandardExtensions().isRealtimeProcessingRequired().value) {
        aap::a_log_f(AAP_LOG_LEVEL_WARN, AAP_JUCE_LOG_TAG, "Plugin requires realtime processing. It stays in realtime mode.");
        return;
    }
    auto result = native->getStandardExtensions().setOfflineMode(
            offline ? AAP_OFFLINE_RENDERING_MODE_OFFLINE : AAP_OFFLINE_RENDERING_MODE_REALTIME);
    if (result.isOk() && result.value == AAP_OFFLINE_RENDERING_RESULT_OK)
        offline_mode_applied = offline;
    else
        aap::a_log_f(AAP_LOG_LEVEL_ERROR, AAP_JUCE_LOG_TAG, "Plugin did not accept offline mode %d: %s", (int) offline, result.error.c_str());
}

void
AndroidAudioPluginInstance::prepareToPlay(double sampleRate, int maximumExpectedSamplesPerBlock) {
    sample_rate = (int) sampleRate;
    block_size = maximumExpectedSamplesPerBlock;
    sent_playhead_tempo = 0;
    sent_playhead_meter = 0;
    sent_playhead_playing = false;
    last_played_from = last_played_to = -1.0;

    syncBusLayouts();
    syncEnabledBuses();
    updateChannelOrders();
    native->prepare(maximumExpectedSamplesPerBlock, (int32_t) sampleRate);
    applyOfflineMode();
    // JUCE hosts read the latency after prepareToPlay(), as JUCE plugins set it there.
    updateLatencyFromPlugin();

    aap_midi_in_port = native->getMainEventPortIndex(AAP_PORT_DIRECTION_INPUT);
    aap_midi_out_port = native->getMainEventPortIndex(AAP_PORT_DIRECTION_OUTPUT);

    native->activate();
}

void AndroidAudioPluginInstance::releaseResources() {
    native->deactivate();
}

AndroidAudioPluginInstance::~AndroidAudioPluginInstance() {
    // It returns after any running handler call, so nothing triggers an update afterwards.
    if (auto remote = dynamic_cast<aap::RemotePluginInstance*>(native))
        remote->setBusesChangedHandler({});
    {
        std::lock_guard<std::mutex> lock{latency_instances_lock};
        latency_instances.erase(native);
    }
    cancelPendingUpdate();
    // it does not dispose here; whatever allocated the instance (and passed to the constructor) is responsible.
    native->deactivate();
}

#define MAX_ACCEPTABLE_PROCESS_NANOSECCONDS 10000000 // I think it's fair to say that one plugin taking 10msec. is not appropriate...

int32_t n_warned{0};

const char *AAP_JUCE_TRACE_SECTION_NAME = "aap-juce:host:process";
const char *AAP_JUCE_DSP_TRACE_SECTION_NAME = "aap-juce:host:dsp-process";

void AndroidAudioPluginInstance::processBlock(AudioBuffer<float> &audioBuffer,
                                              MidiBuffer &midiMessages) {
    struct timespec tsBegin, tsDspBegin, tsDspEnd, tsEnd;
#if ANDROID
    if (ATrace_isEnabled()) {
        clock_gettime(CLOCK_REALTIME, &tsBegin);
        ATrace_beginSection(AAP_JUCE_TRACE_SECTION_NAME);
    }
#endif
    preProcessBuffers(audioBuffer, midiMessages);

#if ANDROID
    if (ATrace_isEnabled()) {
        clock_gettime(CLOCK_REALTIME, &tsDspBegin);
        ATrace_beginSection(AAP_JUCE_DSP_TRACE_SECTION_NAME);
    }
#endif
    native->process(audioBuffer.getNumSamples(), 0);
#if ANDROID
    if (ATrace_isEnabled()) {
        clock_gettime(CLOCK_REALTIME, &tsDspEnd);
        ATrace_setCounter(AAP_JUCE_DSP_TRACE_SECTION_NAME,
                          (tsDspEnd.tv_sec - tsDspBegin.tv_sec) * 1000000000 + tsDspEnd.tv_nsec - tsDspBegin.tv_nsec);
        ATrace_endSection();
    }
#endif

    postProcessBuffers(audioBuffer, midiMessages);
#if ANDROID
    if (ATrace_isEnabled()) {
        clock_gettime(CLOCK_REALTIME, &tsEnd);
        ATrace_setCounter(AAP_JUCE_TRACE_SECTION_NAME,
                          (tsEnd.tv_sec - tsBegin.tv_sec) * 1000000000 + tsEnd.tv_nsec - tsBegin.tv_nsec);
        ATrace_endSection();
    }
#endif
}

bool AndroidAudioPluginInstance::hasMidiPort(bool isInput) const {
    for (int i = 0; i < native->getNumPorts(); i++) {
        auto p = native->getPort(i);
        if (p->getPortDirection() == (isInput ? AAP_PORT_DIRECTION_INPUT : AAP_PORT_DIRECTION_OUTPUT) &&
            p->getContentType() == AAP_CONTENT_TYPE_MIDI2 &&
            strstr(p->getName(), "System MIDI") == nullptr)
            return true;
    }
    return false;
}

class AndroidAudioProcessorEditor : public AudioProcessorEditor {
public:
    AndroidAudioProcessorEditor(AudioProcessor *audioProcessor)
            : AudioProcessorEditor(audioProcessor),
              primaryDisplayMetrics(capturePrimaryDisplayMetrics()) {
        setBounds(getDefaultEditorBounds(primaryDisplayMetrics));
    }

    virtual ~AndroidAudioProcessorEditor() {
        getAudioProcessor()->editorBeingDeleted(this);
    }

protected:
    struct DisplayMetrics {
        Rectangle<int> userArea;
        double scale;
    };

    Rectangle<int> getDefaultEditorBounds() const {
        return getDefaultEditorBounds(primaryDisplayMetrics);
    }

    Rectangle<int> getNativeEditorBounds() const {
        return getNativeEditorBounds(primaryDisplayMetrics);
    }

    Rectangle<int> toAndroidPixelBounds(Rectangle<int> bounds) const {
        return toAndroidPixelBounds(bounds, primaryDisplayMetrics);
    }

    const DisplayMetrics& getPrimaryDisplayMetrics() const {
        return primaryDisplayMetrics;
    }

    static Rectangle<int> getDefaultEditorBounds(const DisplayMetrics& metrics) {
        auto screen = metrics.userArea;
        auto width = screen.getWidth() < 600 ? screen.getWidth() : 600;
        auto height = screen.getHeight() < 400 ? screen.getHeight() : 400;
        return {0, 0, width, height};
    }

    static Rectangle<int> getNativeEditorBounds(const DisplayMetrics& metrics) {
        auto screen = metrics.userArea;
        return {0, 0, jmax(1, screen.getWidth()), jmax(1, screen.getHeight())};
    }

    static Rectangle<int> toAndroidPixelBounds(Rectangle<int> bounds, const DisplayMetrics& metrics) {
        auto scale = metrics.scale;
        return {
            roundToInt(bounds.getX() * scale),
            roundToInt(bounds.getY() * scale),
            roundToInt(bounds.getWidth() * scale),
            roundToInt(bounds.getHeight() * scale)
        };
    }

    static DisplayMetrics capturePrimaryDisplayMetrics() {
        if (auto* display = Desktop::getInstance().getDisplays().getPrimaryDisplay())
            return { display->userArea, jmax(1.0, display->scale) };
        return { {0, 0, 600, 400}, 1.0 };
    }

    DisplayMetrics primaryDisplayMetrics;
};

class AndroidNativeAudioProcessorEditor : public AndroidAudioProcessorEditor {
public:
    AndroidNativeAudioProcessorEditor(AudioProcessor *audioProcessor, aap::RemotePluginInstance* native)
            : AndroidAudioProcessorEditor(audioProcessor),
              preferredSizeThread(*this),
              instance((aap::RemotePluginInstance*) native) {
        // We have to make sure to instantiate SurfaceView, which is done at this call.
        instance->prepareSurfaceControlForRemoteNativeUI();
        // Then, before trying to connect to SurfaceControlViewHost, we have to ensure to have client display ID.
        // To ensure that, we have to attach the SurfaceView to the window.
        auto nativeView = instance->getRemoteNativeView();
        auto aView = new AndroidViewComponent();
        aView->setView(nativeView);
        nativeViewComponent = aView;
        this->addAndMakeVisible(aView);
        resized();
        updatePreferredBoundsAndConnect();
    }

    ~AndroidNativeAudioProcessorEditor() override {
        if (nativeViewComponent != nullptr)
            nativeViewComponent->setView(nullptr);

        preferredSizeThread.stopThread(-1);
    }

    void resized() override {
        if (nativeViewComponent)
            nativeViewComponent->setBounds(getLocalBounds());
    }

private:
    class PreferredSizeThread : public Thread {
    public:
        explicit PreferredSizeThread(AndroidNativeAudioProcessorEditor& ownerEditor)
                : Thread("AAP native UI preferred size query"),
                  owner(ownerEditor) {
        }

        void run() override {
            owner.updatePreferredBoundsAndConnectOnWorker();
        }

    private:
        AndroidNativeAudioProcessorEditor& owner;
    };

    void updatePreferredBoundsAndConnect() {
        preferredSizeThread.startThread();
    }

    void updatePreferredBoundsAndConnectOnWorker() {
        Component::SafePointer<AndroidNativeAudioProcessorEditor> safeThis { this };
        auto* remoteInstance = instance;
        const auto metrics = getPrimaryDisplayMetrics();

        int32_t preferredWidth = 0;
        int32_t preferredHeight = 0;
        auto preferredBounds = getDefaultEditorBounds(metrics);

        if (remoteInstance != nullptr &&
            remoteInstance->getRemoteNativeViewPreferredSize(preferredWidth, preferredHeight) &&
            preferredWidth > 0 && preferredHeight > 0) {
            auto screen = metrics.userArea;
            auto scale = metrics.scale;
            auto width = jlimit(1, screen.getWidth(), roundToInt(preferredWidth / scale));
            auto height = jlimit(1, screen.getHeight(), roundToInt(preferredHeight / scale));
            preferredBounds = {0, 0, width, height};
        }

        MessageManager::callAsync([safeThis, preferredBounds] {
            if (safeThis.getComponent() != nullptr)
                safeThis->applyBoundsAndConnect(preferredBounds);
        });
    }

    void applyBoundsAndConnect(Rectangle<int> bounds) {
        if (connected)
            return;
        connected = true;
        setSize(bounds.getWidth(), bounds.getHeight());
        resized();
        auto androidBounds = toAndroidPixelBounds(getBounds());
        instance->connectRemoteNativeView(androidBounds.getWidth(), androidBounds.getHeight());
    }

    PreferredSizeThread preferredSizeThread;
    aap::RemotePluginInstance* instance{};
    AndroidViewComponent* nativeViewComponent{};
    bool connected{false};
};

class AndroidWebAudioProcessorEditor : public AndroidAudioProcessorEditor {
public:
    AndroidWebAudioProcessorEditor(AudioProcessor *audioProcessor, aap::RemotePluginInstance* instance)
    : AndroidAudioProcessorEditor(audioProcessor) {
        auto aView = new AndroidViewComponent();
        auto webView = instance->getRemoteWebView();
        aView->setView(webView);

        aView->setBounds(getBounds());
        this->addAndMakeVisible(aView);
    }
};

bool AndroidAudioPluginInstance::hasEditor() const {
    auto instance = (aap::RemotePluginInstance*) native;
    auto info = instance->getPluginInformation();
    if (info->getUiViewFactory().empty() && info->getUiWeb().empty())
            return false;
    return true;
}

AudioProcessorEditor *AndroidAudioPluginInstance::createEditor() {
    auto instance = (aap::RemotePluginInstance*) native;
    auto info = instance->getPluginInformation();
    if (info->getUiViewFactory().empty())
        return new AndroidWebAudioProcessorEditor(this, instance);
    else
        return new AndroidNativeAudioProcessorEditor(this, instance);
}

void AndroidAudioPluginInstance::fillInPluginDescription(PluginDescription &description) const {
    fillPluginDescriptionFromNativeInstance(description, native);
}

const aap::PluginInformation *
AndroidAudioPluginFormat::findPluginInformationFrom(const PluginDescription &desc) {
    auto list = aap::PluginListSnapshot::queryServices();
    return list.getPluginInformation(desc.fileOrIdentifier.toRawUTF8());
}

AndroidAudioPluginFormat::AndroidAudioPluginFormat() {
    plugin_list_snapshot = aap::PluginListSnapshot::queryServices();
#if ANDROID
    // FIXME: retrieve serviceConnectorInstanceId, not 0
    plugin_client_connections = aap::getPluginConnectionListByConnectorInstanceId(0, true);
    android_host = std::make_unique<aap::PluginClient>(plugin_client_connections, &plugin_list_snapshot);
    auto list = aap::PluginListSnapshot::queryServices();
    for (int i = 0; i < list.getNumPluginInformation(); i++) {
        auto d = list.getPluginInformation(i);
        auto dst = new PluginDescription();
        // Channel counts are known only from an instance's buses (see fillInPluginDescription()).
        fillPluginDescriptionFromNativeCommon(*dst, *d);
        cached_descs.set(d, dst);
    }
#else
    // FIXME: desktop implementation is missing
#endif
}

AndroidAudioPluginFormat::~AndroidAudioPluginFormat() {}

void AndroidAudioPluginFormat::findAllTypesForFile(OwnedArray <PluginDescription> &results,
                                                   const String &fileOrIdentifier) {
    // For Android `fileOrIdentifier` is a service name, and for desktop it is a specific `aap_metadata.xml` file.
#if ANDROID
    auto id = fileOrIdentifier.toRawUTF8();
    // So far there is no way to perform query (without Java help) it is retrieved from cached list.
    auto snapshot = aap::PluginListSnapshot::queryServices();
    for (int i = 0; i < snapshot.getNumPluginInformation(); i++) {
        auto p = snapshot.getPluginInformation(i);
        if (strcmp(p->getPluginPackageName().c_str(), id) == 0) {
            auto d = new PluginDescription();
            juce_plugin_descs.add(d);
            fillPluginDescriptionFromNativeCommon(*d, *p);
            results.add(d);
        }
    }
#else
    auto metadataPath = fileOrIdentifier.toRawUTF8();
    std::vector<PluginInformation*> plugins{};
    aap::aap_parse_plugin_descriptor_into(nullptr, nullptr, metadataPath, plugins);
    for (auto p : plugins) {
        auto dst = new PluginDescription();
        juce_plugin_descs.add(dst); // to automatically free when disposing `this`.
        fillPluginDescriptionFromNative(*dst, *p);
        results.add(dst);
        // FIXME: not sure if we should add it here. There is no ther timing to do this at desktop.
        cached_descs.set(p, dst);
    }
#endif
}

// Each plugin service numbers its own instances, so plugins from two services can share an ID.
// One service serves each plugin, so the plugin ID and the instance ID together are unique.
PluginInstance* AndroidAudioPluginFormat::findCreatedInstance(const std::string& pluginId, int32_t instanceId) {
    for (size_t i = 0; i < android_host->getInstanceCount(); i++) {
        auto instance = android_host->getInstanceByIndex((int32_t) i);
        auto info = instance ? instance->getPluginInformation() : nullptr;
        if (info && info->getPluginID() == pluginId && instance->getInstanceId() == instanceId)
            return instance;
    }
    return nullptr;
}

void AndroidAudioPluginFormat::createPluginInstance(const PluginDescription &description,
                                                    double initialSampleRate,
                                                    int initialBufferSize,
                                                    PluginCreationCallback callback) {
    auto pluginInfo = findPluginInformationFrom(description);
    if (pluginInfo == nullptr) {
        String error("");
        error << "Android Audio Plugin " << description.name << "was not found.";
        callback(nullptr, error);
    } else {
        auto identifier = pluginInfo->getPluginID();
        // If the plugin service is not connected yet, then connect asynchronously with the callback
        // that processes instancing and invoke user callback (PluginCreationCallback).
        std::function<void(int32_t,std::string&)> aapCallback = [this, callback, identifier](int32_t instanceID, std::string& error) {
            if (!error.empty()) {
                callback(nullptr, error);
                return;
            }
            auto androidInstance = findCreatedInstance(identifier, instanceID);
            if (!androidInstance) {
                callback(nullptr, String{"Created AAP instance "} + String{instanceID} + " did not match plugin " + String{identifier});
                return;
            }
            callback(std::make_unique<AndroidAudioPluginInstance>(androidInstance), "");
        };
        auto service = plugin_client_connections->getServiceHandleForConnectedPlugin(pluginInfo->getPluginPackageName(), pluginInfo->getPluginLocalName());
        if (service != nullptr) {
            auto result = android_host->createInstance(identifier, true);
            aapCallback(result.value, result.error);
        } else {
            std::function<void(std::string&)> cb = [identifier,aapCallback,this](std::string& error) {
                if (error.empty()) {
                    auto result = android_host->createInstance(identifier, true);
                    aapCallback(result.value, result.error);
                }
                else
                    aapCallback(-1, error);
            };
            // Make sure we launch a non-main thread
            Thread::launch([this, pluginInfo, cb] {
                PluginClientSystem::getInstance()->ensurePluginServiceConnected(plugin_client_connections, pluginInfo->getPluginPackageName(), cb);
            });
        }
    }
}

StringArray AndroidAudioPluginFormat::searchPathsForPlugins(const FileSearchPath &directoriesToSearch,
                                  bool recursive,
                                  bool allowPluginsWhichRequireAsynchronousInstantiation) {
    std::vector<std::string> paths{};
    StringArray ret{};
    auto list = aap::PluginListSnapshot::queryServices();
    for (int i = 0; i < list.getNumPluginInformation(); i++) {
        auto package = list.getPluginInformation(i)->getPluginPackageName();
        if (!std::binary_search(paths.begin(), paths.end(), package))
            paths.emplace_back(package);
    }
    for (auto p : paths)
        ret.add(p);
    return ret;
}

FileSearchPath AndroidAudioPluginFormat::getDefaultLocationsToSearch() {
    FileSearchPath ret{};
#if ANDROID
    // JUCE crashes if invalid path is returned here, so we have to resort to dummy path.
    //  JUCE design is lame on file systems in general.
    File dir{"/"};
    ret.add(dir);
#else
    for (auto path : PluginClientSystem::getInstance()->getPluginPaths()) {
        if(!File::isAbsolutePath(path)) // invalid path
            continue;
        File dir{path};
        if (dir.exists())
            ret.add(dir);
    }
#endif
    return ret;
}

} // namespace
