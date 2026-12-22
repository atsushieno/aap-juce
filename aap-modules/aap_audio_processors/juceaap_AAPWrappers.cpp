
#include <ctime>
#include <mutex>
#include <atomic>
#include <memory>
#include <optional>
#include <map>
#include <algorithm>
#include <cstddef>
#include <limits>
#include <unordered_set>
#include <juce_audio_processors/juce_audio_processors.h>
#include "aap/android-audio-plugin.h"
#include "aap/core/host/plugin-host.h"
#include "aap/core/local_logging.h"
#include "aap/ext/presets.h"
#include "aap/ext/state.h"
#include "aap/ext/midi.h"
#include "aap/ext/parameters.h"
#include "aap/ext/plugin-info.h"
#include "aap/ext/buses.h"
#include "aap/ext/offline-rendering.h"
#include "aap/ext/tail.h"
#include "aap/ext/latency.h"
#include "aap/ext/gui.h"
#include "cmidi2.h"
#include "juceaap_bus_layouts.h"

#if ANDROID
#include <dlfcn.h>
#include <jni.h>
#include <android/looper.h>
#include <android/trace.h>
#endif

using namespace juce;

#define AAP_JUCE_TAG "AAP-JUCE"

extern juce::AudioProcessor *
createPluginFilter(); // it is defined in each Audio plugin project (by Projucer).

#if ANDROID
namespace juce { void juce_ensureEventsLoopStarted() __attribute__((weak)); }
#endif

static void juceaap_ensureEventsLoopStarted() {
#if ANDROID
    if (juce::juce_ensureEventsLoopStarted != nullptr) {
        juce::juce_ensureEventsLoopStarted();
        return;
    }
#endif
    juce::MessageManager::getInstance();
}

template <typename Fn>
static auto juceaap_callOnExistingMessageThreadIfNeeded(Fn&& fn) -> decltype(fn()) {
    using Result = decltype(fn());

    if (auto* mm = juce::MessageManager::getInstanceWithoutCreating()) {
        if (mm->isThisTheMessageThread() || mm->currentThreadHasLockedMessageManager())
            return fn();

        if constexpr (std::is_void_v<Result>) {
            struct Context {
                Fn* fn;
            } context { &fn };

            auto invoke = [] (void* userData) -> void* {
                auto* ctx = static_cast<Context*>(userData);
                (*ctx->fn)();
                return nullptr;
            };

            mm->callFunctionOnMessageThread(invoke, &context);
            return;
        } else {
            struct Context {
                Fn* fn;
                Result result;
            } context { &fn, Result{} };

            auto invoke = [] (void* userData) -> void* {
                auto* ctx = static_cast<Context*>(userData);
                ctx->result = (*ctx->fn)();
                return nullptr;
            };

            mm->callFunctionOnMessageThread(invoke, &context);
            return context.result;
        }
    }

    return fn();
}

extern "C" { int juce_aap_wrapper_last_error_code{0}; }

#define JUCEAAP_SUCCESS 0
#define JUCEAAP_ERROR_INVALID_BUFFER -1
#define JUCEAAP_ERROR_PROCESS_BUFFER_ALTERED -2
#define JUCEAAP_ERROR_CHANNEL_IN_OUT_NUM_MISMATCH -3

// JUCE-AAP port mappings:
//
// 	JUCE AudioBuffer 0..nOut-1 -> AAP output ports 0..nOut-1
//  JUCE AudioBuffer nOut..nIn+nOut-1 -> AAP input ports nOut..nIn+nOut-1
//  IF exists JUCE MIDI input buffer -> AAP MIDI input port nIn+nOut
//  IF exists JUCE MIDI output buffer -> AAP MIDI output port last

// The JNI entry points for the plugin UI (at the end of this file) are exported by every JUCE plugin
// library. When more than one of them is loaded in a process, Java binds the native methods to only
// one of them, whichever plugin the instance belongs to. They reach the library that created the
// instance (and its own JUCE runtime) through this interface. It is the first base class of
// JuceAAPWrapper, so that its vtable layout does not depend on JUCE.
class JuceAAPAndroidViewSupport {
public:
    virtual void addAndroidView(void* parentLinearLayout) = 0;
    virtual void getAndroidViewPreferredSize(int& width, int& height) = 0;
    virtual void removeAndroidView(void* parentLinearLayout) = 0;
};

class JuceAAPWrapper : public JuceAAPAndroidViewSupport, juce::AudioPlayHead, juce::AudioProcessorListener {
    AndroidAudioPlugin *aap;
    const char *plugin_unique_id;
    int sample_rate;
    AndroidAudioPluginHost host;
    aap_buffer_t *buffer;
    aap_state_t state{nullptr, 0};
    juce::AudioProcessor *juce_processor;
    juce::HeapBlock<float*> juce_channels;
    // backs JUCE process block channels that have no AAP port buffer.
    juce::HeapBlock<float> juce_scratch;
    int juce_num_channels{0};
    juce::AudioSampleBuffer juce_audio_buffer;

    juce::MidiBuffer juce_midi_messages;
    int32_t aap_midi2_in_port{-1}, aap_midi2_out_port{-1};
    // An AAP audio port and the JUCE process block channel for it, over all the JUCE buses.
    struct ChannelMapping {
        int32_t aap_port;
        int juce_channel;
    };
    std::vector<ChannelMapping> audio_in_mappings{};
    std::vector<ChannelMapping> audio_out_mappings{};

    struct PendingParameterChange {
        uint16_t index{0};
        float value{0};
    };
    std::mutex pending_parameter_changes_lock{};
    std::vector<PendingParameterChange> pending_parameter_changes{};
    std::vector<float> last_parameter_values{};

#if JUCEAAP_HAVE_AUDIO_PLAYHEAD_NEW_POSITION_INFO
    using PlayHeadPosition = juce::AudioPlayHead::PositionInfo;
#else
    using PlayHeadPosition = juce::AudioPlayHead::CurrentPositionInfo;
#endif
    PlayHeadPosition play_head_position;

    static double getPlayHeadBpm(const PlayHeadPosition& position) {
#if JUCEAAP_HAVE_AUDIO_PLAYHEAD_NEW_POSITION_INFO
        return position.getBpm().orFallback(120.0);
#else
        return position.bpm;
#endif
    }

    static bool isPlayHeadPlaying(const PlayHeadPosition& position) {
#if JUCEAAP_HAVE_AUDIO_PLAYHEAD_NEW_POSITION_INFO
        return position.getIsPlaying();
#else
        return position.isPlaying;
#endif
    }

    static void setPlayHeadPlaying(PlayHeadPosition& position, bool isPlaying) {
#if JUCEAAP_HAVE_AUDIO_PLAYHEAD_NEW_POSITION_INFO
        position.setIsPlaying(isPlaying);
#else
        position.isPlaying = isPlaying;
#endif
    }

    static void rewindPlayHead(PlayHeadPosition& position) {
#if JUCEAAP_HAVE_AUDIO_PLAYHEAD_NEW_POSITION_INFO
        position.setTimeInSamples(0);
        position.setTimeInSeconds(0.0);
        position.setPpqPosition(0.0);
        position.setPpqPositionOfLastBarStart(0.0);
#else
        position.timeInSamples = 0;
        position.timeInSeconds = 0;
        position.ppqPosition = 0;
        position.ppqPositionOfLastBarStart = 0;
#endif
    }

    // How far the transport moves within a process() call. It does not move while it is stopped.
    struct PlayHeadAdvance {
        int32_t frames{0};
        double quarterNotes{0.0};
    };
    int android_preferred_view_width{0};
    int android_preferred_view_height{0};
    JavaVM* jvm{nullptr};
    // The JuceAudioProcessorEditorView (global ref) that the active editor is attached to.
    jobject android_editor_parent{nullptr};

public:
    JuceAAPWrapper(AndroidAudioPlugin *plugin, const char *pluginUniqueId,
                   AndroidAudioPluginHost *aapHost)
            : aap(plugin), host(*aapHost) {
#if ANDROID
        typedef JavaVM*(*getJVMFunc)();
        auto libaap = dlopen("libandroidaudioplugin.so", RTLD_NOW);
        auto getJVM = (getJVMFunc) dlsym(libaap, "_ZN3aap15get_android_jvmEv"); // aap::get_android_jvm()
        jvm = getJVM();
        JNIEnv *env;
        jvm->AttachCurrentThread(&env, nullptr);
        auto looperClass = env->FindClass("android/os/Looper");
        auto myLooperMethod = env->GetStaticMethodID(looperClass, "myLooper",
                                                     "()Landroid/os/Looper;");
        auto prepareMethod = env->GetStaticMethodID(looperClass, "prepare", "()V");
        auto existingLooper = env->CallStaticObjectMethod(looperClass, myLooperMethod);
        if (!existingLooper)
            env->CallStaticVoidMethod(looperClass, prepareMethod);
#endif
        plugin_unique_id = pluginUniqueId == nullptr ? nullptr : strdup(pluginUniqueId);

        // Note that if we did not have invoked MessageManager::getInstance() until here, it will crash.
        // It must have been done at initialiseJUCE().
        juce_processor = createPluginFilter();
        // The bus layout is reported to the host before prepare(), so the main buses are enabled here.
        enableMainBuses();

        publishParameterList();

        last_latency = getLatencyInSamples();
        juce_processor->addListener(this);
        last_parameter_values = snapshotParameterValues();
    }

    virtual ~JuceAAPWrapper() {
        // Timers and editors must be torn down on the message thread before their processor.
        juceaap_callOnExistingMessageThreadIfNeeded([&] {
            juce_processor->removeListener(this);
            latency_notifier.cancelPendingUpdate();
            if (auto editor = juce_processor->getActiveEditor())
                deleteActiveEditor(editor);
            juce_processor->releaseResources();
            delete juce_processor;
            juce_processor = nullptr;
            setAndroidEditorParent(nullptr);
        });

        if (state.data != nullptr)
            free((void *) state.data);
        if (plugin_unique_id != nullptr)
            free((void *) plugin_unique_id);
        delete aap_parameter_list.load();
    }

#if JUCEAAP_HAVE_AUDIO_PLAYHEAD_NEW_POSITION_INFO
    Optional<PositionInfo> getPosition() const override {
        return play_head_position;
    }
#else
    bool getCurrentPosition(juce::AudioPlayHead::CurrentPositionInfo &result) override {
        result = play_head_position;
        return true;
    }
#endif

    AndroidAudioPluginHost& getHost() { return host; }

    const char* getPluginId() { return plugin_unique_id; }

    struct EnumRange {
        int32_t start;
        int32_t count;
    };

    // Immutable once published; getters may read it from Binder, worker and audio threads at any time.
    struct AAPParameterList {
        std::vector<aap_parameter_info_t> params{};
        std::vector<aap_parameter_enum_t> enums{};
        std::map<int32_t,EnumRange> enumRanges{};
    };

    std::atomic<const AAPParameterList*> aap_parameter_list{nullptr};
    std::atomic<int32_t> aap_parameter_list_readers{0};
    std::mutex aap_parameter_list_publisher_lock{};
    std::vector<std::unique_ptr<const AAPParameterList>> retired_aap_parameter_lists{};

    // Lock-free for readers: a retired list is freed only after a publish finds no reader in progress.
    template <typename Func>
    auto readParameterList(Func func) {
        aap_parameter_list_readers.fetch_add(1);
        struct ReaderRelease {
            std::atomic<int32_t>& readers;
            ~ReaderRelease() { readers.fetch_sub(1, std::memory_order_release); }
        } release{aap_parameter_list_readers};
        return func(*aap_parameter_list.load());
    }

    void publishParameterList() {
        auto list = buildParameterList();
        std::lock_guard<std::mutex> lock(aap_parameter_list_publisher_lock);
        auto retired = aap_parameter_list.exchange(list.release());
        if (retired)
            retired_aap_parameter_lists.emplace_back(retired);
        if (aap_parameter_list_readers.load() == 0)
            retired_aap_parameter_lists.clear();
    }

    static void registerParameter(AAPParameterList& list, juce::String path, juce::AudioProcessorParameter* para) {
        aap_parameter_info_t info{};
        strncpy(info.path, path.toRawUTF8(), sizeof(info.path));
        info.stable_id = static_cast<int16_t>(para->getParameterIndex());
        auto nameMax = sizeof(info.display_name);
        auto paramName = para->getName((int32_t) nameMax);
        strncpy(info.display_name, paramName.toRawUTF8(), nameMax);
        info.min_value = 0.0;
        info.max_value = 1.0;
        info.default_value = para->getDefaultValue();
        auto ranged = dynamic_cast<juce::RangedAudioParameter *>(para);
        auto range = ranged ? ranged->getNormalisableRange() : juce::NormalisableRange<float>{};
        if (ranged) {
            if (std::isnormal(range.start) || range.start == 0.0)
                info.min_value = range.start;
            if (std::isnormal(range.end) || range.end == 0.0)
                info.max_value = range.end;
            info.default_value = range.convertFrom0to1(para->getDefaultValue());
        }
        auto names = para->getAllValueStrings();
        if (!names.isEmpty()) {
            list.enumRanges[info.stable_id] = {(int32_t) list.enums.size(), names.size()};
            for (auto name : names) {
                aap_parameter_enum_t e{};
                auto enumValue = para->getValueForText(name);
                e.value = ranged ? range.convertFrom0to1(enumValue) : enumValue;
                strncpy(e.name, name.toRawUTF8(), sizeof(e.name));
                list.enums.push_back(e);
            }
        }
        list.params.push_back(info);
    }

    static void registerParameters(AAPParameterList& list, juce::String path, const juce::AudioProcessorParameterGroup::AudioProcessorParameterNode* node) {
        auto group = node->getGroup();
        if (group != nullptr) {
            juce::String curPath = path + "/" + group->getName();
            for (const auto childPara : *group)
                registerParameters(list, curPath, childPara);
        } else {
            auto para = node->getParameter();
            registerParameter(list, path, para);
        }
    }

    std::unique_ptr<AAPParameterList> buildParameterList() {
        auto list = std::make_unique<AAPParameterList>();

        auto &tree = juce_processor->getParameterTree();
        for (auto node : tree)
            registerParameters(*list, "", node);
        if (list->params.empty())
            for (auto para : juce_processor->getParameters())
                registerParameter(*list, "", para);
        if (list->params.empty()) {
            // Some classic plugins (such as OB-Xd) do not return parameter objects.
            // They still return parameter names, so we can still generate AAP parameters.
            for (int i = 0, n = juce_processor->getNumParameters(); i < n; i++) {
                aap_parameter_info_t p{};
                p.stable_id = (int16_t) i;
                strncpy(p.display_name, juce_processor->getParameterName(i).toRawUTF8(), sizeof(p.display_name));
                p.min_value = 0.0;
                p.max_value = 1.0;
                p.default_value = juce_processor->getParameter(i);
                list->params.push_back(p);
            }
        }
        return list;
    }

    void notifyParametersChanged() {
        publishParameterList();
        auto ext = (aap_parameters_host_extension_t *) host.get_extension(&host, AAP_PARAMETERS_EXTENSION_URI);
        if (ext)
            ext->notify_parameters_changed(ext, &host);
    }

    // JUCE plugins report 0 or less for no tail and infinity for an endless one, as in JUCE VST3.
    double getTailLengthInSeconds() {
        auto length = juce_processor->getTailLengthSeconds();
        return length > 0.0 ? length : 0.0;
    }

    // JUCE has no tail change notification, so updateHostDisplay() and re-preparation are checked.
    void notifyTailLengthIfChanged() {
        auto length = getTailLengthInSeconds();
        if (last_tail_length.exchange(length) == length)
            return;
        auto ext = (aap_tail_host_extension_t *) host.get_extension(&host, AAP_TAIL_EXTENSION_URI);
        if (ext && ext->notify_tail_length_changed)
            ext->notify_tail_length_changed(ext, &host);
    }

    int32_t getLatencyInSamples() {
        auto latency = juce_processor->getLatencySamples();
        return latency > 0 ? latency : 0;
    }

    // setLatencySamples() always reaches audioProcessorChanged(), possibly on the audio thread.
    // notify_latency_changed() is RT-unsafe, so other threads defer it to the message thread.
    void notifyLatencyIfChanged() {
        auto latency = getLatencyInSamples();
        if (last_latency.exchange(latency) == latency)
            return;
        if (juce::MessageManager::existsAndIsCurrentThread())
            sendLatencyChanged();
        else
            latency_notifier.triggerAsyncUpdate();
    }

    void sendLatencyChanged() {
        auto ext = (aap_latency_host_extension_t *) host.get_extension(&host, AAP_LATENCY_EXTENSION_URI);
        if (ext && ext->notify_latency_changed)
            ext->notify_latency_changed(ext, &host);
    }

    // juce::AudioProcessorListener implementation
    void audioProcessorParameterChanged(juce::AudioProcessor* processor, int parameterIndex, float newValue) override {
        enqueueParameterChange(parameterIndex, newValue);
        updateTrackedParameterValue(parameterIndex, newValue);
    }

#if JUCEAAP_AUDIO_PROCESSOR_CHANGE_DETAILS_UNAVAILABLE
    void audioProcessorChanged(juce::AudioProcessor* processor) override {
        enqueueChangedParameters(last_parameter_values);
        last_parameter_values = snapshotParameterValues();
        // We cannot tell whether parameter info has changed, so assume it has.
        notifyParametersChanged();
        notifyTailLengthIfChanged();
        notifyLatencyIfChanged();
    }
#else
    void audioProcessorChanged(juce::AudioProcessor* processor, const juce::AudioProcessorListener::ChangeDetails &details) override {
        enqueueChangedParameters(last_parameter_values);
        last_parameter_values = snapshotParameterValues();
        if (details.parameterInfoChanged)
            notifyParametersChanged();
        notifyTailLengthIfChanged();
        notifyLatencyIfChanged();
    }
#endif

    JNIEnv* getJNIEnv() {
        JNIEnv* env{nullptr};
        if (jvm->GetEnv((void**) &env, JNI_VERSION_1_6) != JNI_OK)
            jvm->AttachCurrentThread(&env, nullptr);
        return env;
    }

    void setAndroidEditorParent(jobject parent) {
        if (android_editor_parent != nullptr)
            getJNIEnv()->DeleteGlobalRef(android_editor_parent);
        android_editor_parent = parent;
    }

    AudioProcessorEditor* createActiveEditor() {
#if AAP_JUCE_HAS_HEADLESS_PROCESSOR
        return juce_processor->createEditorAndMakeActive();
#else
        return juce_processor->createEditorIfNeeded();
#endif
    }

    // Since JUCE 8.0.11 the processor holds the active editor as a raw pointer that only
    // editorBeingDeleted() clears (it used to be a SafePointer), so it must always precede deletion.
    // editorBeingDeleted() is not for public use, but we implementors are kind of non-public user here...
    void deleteActiveEditor(AudioProcessorEditor* editor) {
        juce_processor->editorBeingDeleted(editor);
        delete editor;
    }

    void addAndroidView(void* parentLinearLayout) override {
        juceaap_ensureEventsLoopStarted();
        // parentLinearLayout is a JNI local ref, which does not outlive this call.
        auto parent = getJNIEnv()->NewGlobalRef((jobject) parentLinearLayout);
        auto creator = [this, parent] {
            // The editor may still be alive if its previous view was not destroyed, or if another
            // UI session shows it. Move it to this view then; since JUCE 8.0.11
            // createEditorIfNeeded() does not return the active editor anymore.
            auto editor = juce_processor->getActiveEditor();
            if (editor == nullptr)
                editor = createActiveEditor();
            if (editor == nullptr) {
                getJNIEnv()->DeleteGlobalRef(parent);
                return;
            }

            if (editor->isOnDesktop())
                editor->removeFromDesktop();

            editor->setVisible(true);
            editor->addToDesktop(0, parent);
            setAndroidEditorParent(parent);
        };
        if (juce::MessageManager::getInstance()->isThisTheMessageThread())
            creator();
        else
            juce::MessageManager::callAsync(creator);
    }

    void removeAndroidView(void* parentLinearLayout) override {
        auto env = getJNIEnv();
        auto parent = env->NewGlobalRef((jobject) parentLinearLayout);
        juceaap_callOnExistingMessageThreadIfNeeded([this, parent] {
            // If the editor has moved to another view, that view's UI session still shows it.
            if (android_editor_parent == nullptr || !getJNIEnv()->IsSameObject(android_editor_parent, parent))
                return;
            setAndroidEditorParent(nullptr);
            if (auto editor = juce_processor->getActiveEditor())
                deleteActiveEditor(editor);
        });
        env->DeleteGlobalRef(parent);
    }

    void getAndroidViewPreferredSize(int& width, int& height) override {
        juceaap_ensureEventsLoopStarted();
        if (android_preferred_view_width > 0 && android_preferred_view_height > 0) {
            width = android_preferred_view_width;
            height = android_preferred_view_height;
            return;
        }

        struct Query {
            JuceAAPWrapper* wrapper;
            int width{0};
            int height{0};
        } query{this};

        auto querySize = [](void* userData) -> void* {
            auto* q = static_cast<Query*>(userData);

            if (! q->wrapper->juce_processor->hasEditor())
                return nullptr;

            auto readEditorSize = [&] (AudioProcessorEditor& editor) {
                auto scale = 1.0;
                if (auto* display = Desktop::getInstance().getDisplays().getPrimaryDisplay())
                    scale = display->scale;

                q->width = roundToInt(editor.getWidth() * scale);
                q->height = roundToInt(editor.getHeight() * scale);
            };

            if (auto* editor = q->wrapper->juce_processor->getActiveEditor()) {
                readEditorSize(*editor);
                return nullptr;
            }

            auto editor = q->wrapper->createActiveEditor();
            if (editor == nullptr)
                return nullptr;

            readEditorSize(*editor);
            q->wrapper->deleteActiveEditor(editor);
            return nullptr;
        };

        if (juce::MessageManager::getInstance()->isThisTheMessageThread())
            querySize(&query);
        else
            juce::MessageManager::getInstance()->callFunctionOnMessageThread(querySize, &query);

        if (query.width > 0 && query.height > 0) {
            android_preferred_view_width = query.width;
            android_preferred_view_height = query.height;
        }

        width = android_preferred_view_width;
        height = android_preferred_view_height;
    }

    void allocateBuffer(aap_buffer_t *aapBuffer) {
        if (!aapBuffer) {
            errno = juce_aap_wrapper_last_error_code = JUCEAAP_ERROR_INVALID_BUFFER;
            aap::a_log_f(AAP_LOG_LEVEL_ERROR, AAP_JUCE_TAG, "null buffer passed to allocateBuffer()");
            return;
        }

        enableMainBuses();
        // JUCE processes in place: an input channel and an output channel share the same index.
        juce_num_channels = jmax(juce_processor->getTotalNumInputChannels(), juce_processor->getTotalNumOutputChannels());
        juce_channels.calloc(juce_num_channels);
        juce_scratch.calloc((size_t) juce_num_channels * aapBuffer->num_frames(aapBuffer));

        juce_audio_buffer.setSize(juce_num_channels, aapBuffer->num_frames(aapBuffer));

        // allocates juce_buffer. No need to interpret content.
        this->buffer = aapBuffer;
        juce_midi_messages.clear();
    }

    void enableMainBuses() {
        if (juce_processor->getBusCount(true) > 0)
            juce_processor->getBus(true, 0)->enable();
        if (juce_processor->getBusCount(false) > 0)
            juce_processor->getBus(false, 0)->enable();
    }

    // Buses extension: JUCE buses are AAP audio buses, in the same order.
    int32_t getAudioBusCount(bool isInput) { return juce_processor->getBusCount(isInput); }

    aap_bus_info_t getAudioBus(bool isInput, int32_t index) {
        aap_bus_info_t info{};
        auto bus = juce_processor->getBus(isInput, index);
        if (!bus)
            return info;
        info.id = (uint32_t) ((isInput ? 0 : 0x100) + index);
        info.kind = AAP_BUS_KIND_AUDIO;
        info.direction = isInput ? AAP_PORT_DIRECTION_INPUT : AAP_PORT_DIRECTION_OUTPUT;
        info.role = index == 0 ? AAP_BUS_ROLE_MAIN : AAP_BUS_ROLE_AUX;
        strncpy(info.name, bus->getName().toRawUTF8(), AAP_MAX_BUS_NAME_CHARS - 1);
        auto layout = bus->isEnabled() ? bus->getCurrentLayout() : bus->getLastEnabledLayout();
        info.channel_count = layout.size();
        strncpy(info.layout, juceaap::toAAPBusLayout(layout).c_str(), AAP_MAX_BUS_LAYOUT_CHARS - 1);
        if (index > 0)
            info.flags = AAP_BUS_FLAG_OPTIONAL | (bus->isEnabledByDefault() ? AAP_BUS_FLAG_ENABLED_BY_DEFAULT : 0);
        info.enabled = bus->isEnabled();
        return info;
    }

    juce::AudioProcessor::Bus* findAudioBus(uint32_t id) {
        return id < 0x100 ? juce_processor->getBus(true, (int) id) : id < 0x200 ? juce_processor->getBus(false, (int) id - 0x100) : nullptr;
    }

    static juce::AudioChannelSet& getLayoutOfBus(juce::AudioProcessor::BusesLayout& layouts, juce::AudioProcessor::Bus* bus) {
        return layouts.getChannelSet(bus->isInput(), bus->getBusIndex());
    }

    bool setAudioBusEnabled(uint32_t id, bool enabled) {
        auto bus = findAudioBus(id);
        if (!bus)
            return false;
        auto layouts = juce_processor->getBusesLayout();
        getLayoutOfBus(layouts, bus) = enabled ? bus->getLastEnabledLayout() : juce::AudioChannelSet::disabled();
        if (!juce_processor->checkBusesLayoutSupported(layouts))
            return false;
        juce_processor->releaseResources();
        return juce_processor->setBusesLayout(layouts);
    }

    struct RequestedBusLayouts {
        bool supported{false};
        juce::AudioProcessor::BusesLayout layouts{};
        std::vector<std::pair<juce::AudioProcessor::Bus*, juce::AudioChannelSet>> disabledBuses{};
    };

    RequestedBusLayouts resolveBusLayoutRequest(const aap_bus_layout_request_t& request) {
        RequestedBusLayouts ret{false, juce_processor->getBusesLayout()};
        auto allEnabled = ret.layouts;
        for (int32_t i = 0; i < request.count; i++) {
            auto& entry = request.buses[i];
            auto bus = findAudioBus(entry.id);
            auto set = juceaap::fromAAPBusLayout(entry.layout, entry.channel_count);
            if (!bus || set.isDisabled() || set.size() != entry.channel_count)
                return ret;
            getLayoutOfBus(allEnabled, bus) = set;
            if (bus->isEnabled())
                getLayoutOfBus(ret.layouts, bus) = set;
            else
                ret.disabledBuses.emplace_back(bus, set);
        }
        ret.supported = juce_processor->checkBusesLayoutSupported(ret.layouts) && juce_processor->checkBusesLayoutSupported(allEnabled);
        return ret;
    }

    bool isAudioBusLayoutSupported(const aap_bus_layout_request_t& request) { return resolveBusLayoutRequest(request).supported; }

    // Applies the requested layout, if the JUCE processor supports it. The host prepares it again.
    bool applyAudioBusLayout(const aap_bus_layout_request_t& request) {
        const auto current = juce_processor->getBusesLayout();
        auto [supported, layouts, disabledBuses] = resolveBusLayoutRequest(request);
        if (!supported)
            return false;
        juce_processor->releaseResources();
        if (!juce_processor->setBusesLayout(layouts))
            return false;
        for (size_t i = 0; i < disabledBuses.size(); i++) {
            auto& [bus, set] = disabledBuses[i];
            auto previous = bus->getLastEnabledLayout();
            if (bus->setCurrentLayoutWithoutEnabling(set)) {
                set = previous;
                continue;
            }
            juce_processor->setBusesLayout(current);
            while (i-- > 0)
                disabledBuses[i].first->setCurrentLayoutWithoutEnabling(disabledBuses[i].second);
            return false;
        }
        return true;
    }

    void prepare(int32_t sampleRate, aap_buffer_t *buffer) {
        sample_rate = sampleRate;
        allocateBuffer(buffer);
        if (juce_aap_wrapper_last_error_code != JUCEAAP_SUCCESS)
            return;

        // retrieve AAP MDI2 ports. They are different from juce::AudioProcessor.acceptsMidi()
        auto pluginInfoExt = (aap_host_plugin_info_extension_t*) host.get_extension(&host, AAP_PLUGIN_INFO_EXTENSION_URI);
        if (pluginInfoExt) {
            audio_in_mappings.clear();
            audio_out_mappings.clear();
            std::vector<int32_t> aapAudioIn{}, aapAudioOut{};

            auto pluginInfo = pluginInfoExt->get(pluginInfoExt, &host, plugin_unique_id);
            for (int i = 0, n = pluginInfo.get_port_count(&pluginInfo); i < n; i++) {
                auto port = pluginInfo.get_port(&pluginInfo, i);
                switch (port.content_type(&port)) {
                    case AAP_CONTENT_TYPE_MIDI2:
                        if (port.direction(&port) == AAP_PORT_DIRECTION_INPUT)
                            aap_midi2_in_port = i;
                        else
                            aap_midi2_out_port = i;
                        break;
                    case AAP_CONTENT_TYPE_AUDIO:
                        (port.direction(&port) == AAP_PORT_DIRECTION_INPUT ? aapAudioIn : aapAudioOut).emplace_back(i);
                        break;
                    default:
                        break;
                }
            }

            // The k-th AAP audio port of each direction is the k-th channel over the JUCE buses (in bus
            // order), in the AAP channel order of each bus. In bus mode, they match exactly.
            for (bool isInput : {true, false}) {
                auto& aapPorts = isInput ? aapAudioIn : aapAudioOut;
                auto& mappings = isInput ? audio_in_mappings : audio_out_mappings;
                size_t k = 0;
                for (int b = 0, nb = juce_processor->getBusCount(isInput); b < nb; b++)
                    for (auto ch : juceaap::getJuceChannelsInAAPOrder(juce_processor->getBus(isInput, b)->getCurrentLayout())) {
                        if (k < aapPorts.size())
                            mappings.push_back({aapPorts[k], juce_processor->getChannelIndexInProcessBlockBuffer(isInput, b, ch)});
                        k++;
                    }
            }
        }

#if JUCEAAP_HAVE_AUDIO_PLAYHEAD_NEW_POSITION_INFO
        play_head_position.setBpm(120);
        rewindPlayHead(play_head_position);
        // It stays stopped until the host sends Start or Continue.
        setPlayHeadPlaying(play_head_position, false);
        play_head_position.setTimeSignature(juce::AudioPlayHead::TimeSignature{4, 4});
#else
        play_head_position.resetToDefault();
        play_head_position.bpm = 120;
#endif

        // (setPlayConfigDetails() is only for the main buses.)
        juce_processor->setRateAndBufferSizeDetails(sample_rate, buffer->num_frames(buffer));
        juce_processor->setPlayHead(this);

        prepared_frames = buffer->num_frames(buffer);
        juce_processor->setNonRealtime(offline_mode);
        juce_processor->prepareToPlay(sample_rate, prepared_frames);
        // AAP refreshes the host's view of the tail after prepare(), so no notification is needed.
        last_tail_length = getTailLengthInSeconds();
    }

    // JUCE plugins may choose their engine in prepareToPlay(), so a change must go through it.
    // prepare() or activate() does that, as prepareToPlay() may outlast the extension call timeout.
    void setOfflineMode(bool offline) {
        offline_mode = offline;
    }

    void activate() {
        if (juce_processor->isNonRealtime() != offline_mode) {
            juce_processor->releaseResources();
            juce_processor->setNonRealtime(offline_mode);
            juce_processor->prepareToPlay(sample_rate, prepared_frames);
            notifyTailLengthIfChanged();
        }
    }

    bool offline_mode{false};
    int32_t prepared_frames{0};
    // The tail the host last learned of; updateHostDisplay() may come from any thread.
    std::atomic<double> last_tail_length{0.0};
    // The latency the host last learned of; updateHostDisplay() may come from any thread.
    std::atomic<int32_t> last_latency{0};
    struct LatencyNotifier : juce::AsyncUpdater {
        JuceAAPWrapper& owner;
        explicit LatencyNotifier(JuceAAPWrapper& owner) : owner(owner) {}
        void handleAsyncUpdate() override { owner.sendLatencyChanged(); }
    } latency_notifier{*this};
    int32_t default_time_division = 192;

    uint8_t sysex_buffer[4096];
    int32_t sysex_offset{0};

    void enqueueParameterChange(int parameterIndex, float newValue) {
        if (parameterIndex < 0 || parameterIndex > UINT16_MAX)
            return;

        std::lock_guard<std::mutex> lock(pending_parameter_changes_lock);
        pending_parameter_changes.push_back(PendingParameterChange{static_cast<uint16_t>(parameterIndex), newValue});
    }

    void enqueueChangedParameters(const std::vector<float>& oldValues) {
        auto parameters = juce_processor->getParameterTree().getParameters(true);
        if (!parameters.isEmpty()) {
            for (int i = 0; i < parameters.size() && i < oldValues.size(); i++) {
                auto* param = parameters[i];
                if (param == nullptr)
                    continue;
                auto newValue = param->getValue();
                if (newValue != oldValues[i])
                    enqueueParameterChange(param->getParameterIndex(), newValue);
            }
            return;
        }

        for (int i = 0, n = juce_processor->getNumParameters(); i < n && i < oldValues.size(); i++) {
            auto newValue = juce_processor->getParameter(i);
            if (newValue != oldValues[i])
                enqueueParameterChange(i, newValue);
        }
    }

    void updateTrackedParameterValue(int parameterIndex, float newValue) {
        auto parameters = juce_processor->getParameterTree().getParameters(true);
        if (!parameters.isEmpty()) {
            for (int i = 0; i < parameters.size(); i++) {
                auto* param = parameters[i];
                if (param == nullptr || param->getParameterIndex() != parameterIndex)
                    continue;
                if (i >= last_parameter_values.size())
                    last_parameter_values = snapshotParameterValues();
                else
                    last_parameter_values[(size_t) i] = newValue;
                return;
            }
        }

        if (parameterIndex < 0)
            return;
        if ((size_t) parameterIndex >= last_parameter_values.size())
            last_parameter_values = snapshotParameterValues();
        else
            last_parameter_values[(size_t) parameterIndex] = newValue;
    }

    std::vector<float> snapshotParameterValues() {
        std::vector<float> values;
        auto parameters = juce_processor->getParameterTree().getParameters(true);
        if (!parameters.isEmpty()) {
            values.reserve(parameters.size());
            for (auto* param : parameters)
                values.push_back(param != nullptr ? param->getValue() : 0);
            return values;
        }

        auto count = juce_processor->getNumParameters();
        values.reserve(count);
        for (int i = 0; i < count; i++)
            values.push_back(juce_processor->getParameter(i));
        return values;
    }

    static const aap_parameter_info_t* findAAPParameterInfoById(const AAPParameterList& list, int id) {
        for (auto& info : list.params)
            if (info.stable_id == id)
                return &info;
        return nullptr;
    }

    uint32_t juceNormalizedToTransportUint32(int parameterIndex, float normalizedValue) {
        return readParameterList([&](const AAPParameterList& list) {
            return juceNormalizedToTransportUint32(findAAPParameterInfoById(list, parameterIndex), parameterIndex, normalizedValue);
        });
    }

    uint32_t juceNormalizedToTransportUint32(const aap_parameter_info_t* info, int parameterIndex, float normalizedValue) {
        auto* param = findJUCEParameter(parameterIndex);
        auto plainValue = (double) normalizedValue;
        if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(param))
            plainValue = ranged->getNormalisableRange().convertFrom0to1(normalizedValue);
        if (info == nullptr)
            return aapParameterNormalizedToUint32(normalizedValue);
        return aapParameterPlainToTransportUint32(info->min_value, info->max_value, plainValue);
    }

    float transportUint32ToJuceNormalized(int parameterIndex, uint32_t transportValue) {
        return readParameterList([&](const AAPParameterList& list) {
            return transportUint32ToJuceNormalized(findAAPParameterInfoById(list, parameterIndex), parameterIndex, transportValue);
        });
    }

    float transportUint32ToJuceNormalized(const aap_parameter_info_t* info, int parameterIndex, uint32_t transportValue) {
        auto* param = findJUCEParameter(parameterIndex);
        auto normalizedValue = aapParameterUint32ToNormalized(transportValue);
        if (info == nullptr)
            return (float) normalizedValue;
        auto plainValue = aapParameterNormalizedToPlain(info->min_value, info->max_value, normalizedValue);
        if (auto* ranged = dynamic_cast<juce::RangedAudioParameter*>(param))
            return ranged->getNormalisableRange().convertTo0to1((float) plainValue);
        return (float) plainValue;
    }

    // Collapses the queue to the newest value per parameter (order-preserving) so a state restore cannot grow it without bound.
    static void coalesceParameterChanges(std::vector<PendingParameterChange>& changes) {
        if (changes.size() < 2)
            return;

        std::vector<PendingParameterChange> deduped;
        deduped.reserve(changes.size());
        std::unordered_set<uint16_t> seen;
        seen.reserve(changes.size());

        for (auto it = changes.rbegin(); it != changes.rend(); ++it)
            if (seen.insert(it->index).second)
                deduped.push_back(*it);

        std::reverse(deduped.begin(), deduped.end());
        changes.swap(deduped);
    }

    void flushParameterChanges(aap_buffer_t* buffer) {
        if (aap_midi2_out_port < 0)
            return;

        if ((uint32_t) aap_midi2_out_port >= buffer->num_ports(buffer))
            return;

        std::vector<PendingParameterChange> changes;
        if (!pending_parameter_changes_lock.try_lock())
            return;
        changes.swap(pending_parameter_changes);
        pending_parameter_changes_lock.unlock();

        if (changes.empty())
            return;

        // Only worth the allocation for pathological bursts; ordinary automation queues a handful per block.
        if (changes.size() > 64)
            coalesceParameterChanges(changes);

        auto* outMidiBuf = (AAPMidiBufferHeader*) buffer->get_buffer(buffer, aap_midi2_out_port);
        const int64_t capacity = buffer->get_buffer_size(buffer, aap_midi2_out_port);

        // One 16-byte SysEx8 UMP per change; the MIDI2 out port is a fixed shared buffer, so emit what fits and requeue the rest (a state restore's batch overruns it and crashes the RT thread otherwise).
        static constexpr int32_t kParameterUmpBytes = 16;

        size_t emitted = 0;
        for (; emitted < changes.size(); emitted++) {
            if ((int64_t) sizeof(AAPMidiBufferHeader) + outMidiBuf->length + kParameterUmpBytes > capacity)
                break;

            auto& change = changes[emitted];
            auto transportValue = juceNormalizedToTransportUint32(change.index, change.value);
            auto* umpDst = (uint32_t*) (void*) ((uint8_t*) outMidiBuf
                                                + sizeof(AAPMidiBufferHeader) + outMidiBuf->length);
            aapMidi2ParameterSysex8(umpDst, umpDst + 1, umpDst + 2, umpDst + 3,
                                    0, 0, 0, 0, change.index, transportValue);
            outMidiBuf->length += kParameterUmpBytes;
        }

        if (emitted < changes.size()) {
            std::lock_guard<std::mutex> lock(pending_parameter_changes_lock);
            pending_parameter_changes.insert(pending_parameter_changes.begin(),
                                             changes.begin() + (std::ptrdiff_t) emitted,
                                             changes.end());
            coalesceParameterChanges(pending_parameter_changes);
        }
    }

    bool readMidi2Parameter(uint8_t *group, uint8_t* channel, uint8_t* key, uint8_t* extra,
                            uint16_t *index, uint32_t *value, cmidi2_ump* ump) {
        auto raw = (uint32_t*) ump;
        return aapReadMidi2ParameterSysex8(group, channel, key, extra, index, value,
                                           *raw, *(raw + 1), *(raw + 2), *(raw + 3));
    }

    PlayHeadAdvance processMidiInputs(aap_buffer_t *audioBuffer, int32_t frameCount, PlayHeadPosition& nextPosition) {
        sysex_offset = 0;
        juce_midi_messages.clear();
        const auto capacity = audioBuffer->get_buffer_size(audioBuffer, aap_midi2_in_port);
        auto* header = static_cast<AAPMidiBufferHeader*>(audioBuffer->get_buffer(audioBuffer, aap_midi2_in_port));
        auto* umpStart = header ? reinterpret_cast<cmidi2_ump*>(header + 1) : nullptr;
        const auto wordCount = header && capacity >= static_cast<int32_t>(sizeof(AAPMidiBufferHeader))
                ? std::min<size_t>(header->length, capacity - sizeof(AAPMidiBufferHeader)) / sizeof(cmidi2_ump)
                : 0;
        uint64_t positionInJRTimestamp = 0;
        auto timestampToFrame = [&] {
            const auto sample = static_cast<double>(positionInJRTimestamp) * sample_rate /
                                CMIDI2_JR_TIMESTAMP_TICKS_PER_SECOND;
            return static_cast<int32_t>(std::min(sample, static_cast<double>(std::max(0, frameCount - 1))));
        };

        double bpm = getPlayHeadBpm(play_head_position);
        bool playing = isPlayHeadPlaying(play_head_position);
        PlayHeadAdvance advance{};
        int32_t lastAdvanceFrame = 0;
        const auto advanceTo = [&](int32_t frame) {
            if (playing) {
                advance.frames += frame - lastAdvanceFrame;
                advance.quarterNotes += bpm * (frame - lastAdvanceFrame) / (60.0 * sample_rate);
            }
            lastAdvanceFrame = frame;
        };
        size_t wordsRead = 0;
        // Playhead updates and parameter changes also apply to processors without MIDI input.
        while (wordsRead < wordCount) {
            auto* ump = umpStart + wordsRead;
            const auto packetWords = cmidi2_ump_get_message_size_bytes(ump) / sizeof(cmidi2_ump);
            if (packetWords > wordCount - wordsRead)
                break;
            wordsRead += packetWords;

            const auto messageType = cmidi2_ump_get_message_type(ump);
            if (messageType == CMIDI2_MESSAGE_TYPE_UTILITY &&
                cmidi2_ump_get_status_code(ump) == CMIDI2_UTILITY_STATUS_JR_TIMESTAMP) {
                positionInJRTimestamp += cmidi2_ump_get_jr_timestamp_timestamp(ump);
                continue;
            }
            if (messageType == CMIDI2_MESSAGE_TYPE_SYSTEM) {
                const auto status = cmidi2_ump_get_status_byte(ump);
                if (status != CMIDI2_SYSTEM_STATUS_START && status != CMIDI2_SYSTEM_STATUS_CONTINUE &&
                    status != CMIDI2_SYSTEM_STATUS_STOP)
                    continue;
                const auto frame = timestampToFrame();
                advanceTo(frame);
                if (status == CMIDI2_SYSTEM_STATUS_START) {
                    rewindPlayHead(nextPosition);
                    advance = {};
                }
                playing = status != CMIDI2_SYSTEM_STATUS_STOP;
                setPlayHeadPlaying(nextPosition, playing);
                // JUCE reports the position at the start of processBlock().
                if (frame == 0)
                    play_head_position = nextPosition;
                continue;
            }
            if (messageType == CMIDI2_MESSAGE_TYPE_FLEX_DATA) {
                if (cmidi2_ump_get_status_byte(ump) != 0x10 || // Complete packet addressed to the group.
                    cmidi2_ump_get_byte_at(ump, 2) != CMIDI2_FLEX_DATA_BANK_SETUP_AND_PERFORMANCE)
                    continue;
                const auto frame = timestampToFrame();
                switch (cmidi2_ump_get_byte_at(ump, 3)) {
                    case CMIDI2_FLEX_DATA_STATUS_SET_TEMPO: {
                        const auto duration = cmidi2_ump_get_32_to_64(ump); // 10 ns per quarter note.
                        if (duration == 0)
                            continue;
                        advanceTo(frame);
                        bpm = 6'000'000'000.0 / duration;
#if JUCEAAP_HAVE_AUDIO_PLAYHEAD_NEW_POSITION_INFO
                        nextPosition.setBpm(bpm);
#else
                        nextPosition.bpm = bpm;
#endif
                        break;
                    }
                    case CMIDI2_FLEX_DATA_STATUS_SET_TIME_SIGNATURE: {
                        const auto numerator = cmidi2_ump_get_byte_at(ump, 4);
                        const auto denominatorPower = cmidi2_ump_get_byte_at(ump, 5);
                        if (numerator == 0 || denominatorPower >= std::numeric_limits<int>::digits)
                            continue;
                        const auto denominator = 1 << denominatorPower;
#if JUCEAAP_HAVE_AUDIO_PLAYHEAD_NEW_POSITION_INFO
                        nextPosition.setTimeSignature(juce::AudioPlayHead::TimeSignature{numerator, denominator});
#else
                        nextPosition.timeSigNumerator = numerator;
                        nextPosition.timeSigDenominator = denominator;
#endif
                        break;
                    }
                    default:
                        continue;
                }
                // JUCE reports the position at the start of processBlock().
                if (frame == 0)
                    play_head_position = nextPosition;
                continue;
            }

            uint8_t paramGroup, paramChannel, paramKey{0}, paramExtra{0};
            uint16_t paramId;
            uint32_t paramValue;
            if (messageType == CMIDI2_MESSAGE_TYPE_SYSEX8_MDS &&
                readMidi2Parameter(&paramGroup, &paramChannel, &paramKey, &paramExtra, &paramId, &paramValue, ump)) {
                auto normalizedValue = transportUint32ToJuceNormalized(paramId, paramValue);
                auto param = findJUCEParameter(paramId);
                if (param != nullptr) {
                    param->setValue(normalizedValue);
                    param->sendValueChangedMessageToListeners (normalizedValue);
                }
                else
                    // The processor is as traditional as not providing parameter tree. We have to resort to traditional API.
                    juce_processor->setParameter(paramId, normalizedValue);
                continue;
            }
        }

        advanceTo(frameCount);
        if (!juce_processor->acceptsMidi() || wordsRead == 0)
            return advance;

        positionInJRTimestamp = 0;
        // We could use cmidi2_convert_ump_to_midi1, but afterward we have to iterate midi1 bytes again...
        CMIDI2_UMP_SEQUENCE_FOREACH(umpStart, wordsRead * sizeof(cmidi2_ump), iter) {
            auto ump = (cmidi2_ump*) iter;
            auto messageType = cmidi2_ump_get_message_type(ump);
            auto statusCode = cmidi2_ump_get_status_code(ump);
            if (messageType == CMIDI2_MESSAGE_TYPE_UTILITY) {
                // Should we also cover JR Clock? how?
                if (statusCode == CMIDI2_UTILITY_STATUS_JR_TIMESTAMP)
                    positionInJRTimestamp += cmidi2_ump_get_jr_timestamp_timestamp(ump);
                continue;
            }

            auto channel = cmidi2_ump_get_channel(ump);
            auto statusByte = statusCode | channel;
            const auto sampleNumber = timestampToFrame();

            switch (messageType) {
                case CMIDI2_MESSAGE_TYPE_MIDI_1_CHANNEL:
                    juce_midi_messages.addEvent(
                            MidiMessage(statusByte,
                                        cmidi2_ump_get_midi1_byte2(ump),
                                        cmidi2_ump_get_midi1_byte3(ump)),
                            sampleNumber);
                    break;
                case CMIDI2_MESSAGE_TYPE_MIDI_2_CHANNEL: {
                    switch (statusCode) {
                        case CMIDI2_STATUS_RPN: {
                            auto data = cmidi2_ump_get_midi2_rpn_data(ump);
                            juce_midi_messages.addEvent(
                                    MidiMessage(CMIDI2_STATUS_CC + channel,
                                                CMIDI2_CC_RPN_MSB,
                                                cmidi2_ump_get_midi2_rpn_msb(ump)),
                                    sampleNumber);
                            juce_midi_messages.addEvent(
                                    MidiMessage(CMIDI2_STATUS_CC + channel,
                                                CMIDI2_CC_RPN_LSB,
                                                cmidi2_ump_get_midi2_rpn_lsb(ump)),
                                    sampleNumber);
                            juce_midi_messages.addEvent(
                                    MidiMessage(CMIDI2_STATUS_CC + channel,
                                                CMIDI2_CC_DTE_MSB,
                                                (uint8_t) (data >> 25) & 0x7F),
                                    sampleNumber);
                            juce_midi_messages.addEvent(
                                    MidiMessage(CMIDI2_STATUS_CC + channel,
                                                CMIDI2_CC_DTE_LSB,
                                                (uint8_t) (data >> 18) & 0x7F),
                                    sampleNumber);
                        } break;
                        case CMIDI2_STATUS_NRPN: {
                            auto data = cmidi2_ump_get_midi2_nrpn_data(ump);
                            juce_midi_messages.addEvent(
                                    MidiMessage(CMIDI2_STATUS_CC + channel,
                                                CMIDI2_CC_NRPN_MSB,
                                                cmidi2_ump_get_midi2_nrpn_msb(ump)),
                                    sampleNumber);
                            juce_midi_messages.addEvent(
                                    MidiMessage(CMIDI2_STATUS_CC + channel,
                                                CMIDI2_CC_NRPN_LSB,
                                                cmidi2_ump_get_midi2_nrpn_lsb(ump)),
                                    sampleNumber);
                            juce_midi_messages.addEvent(
                                    MidiMessage(CMIDI2_STATUS_CC + channel,
                                                CMIDI2_CC_DTE_MSB,
                                                (uint8_t) (data >> 25) & 0x7F),
                                    sampleNumber);
                            juce_midi_messages.addEvent(
                                    MidiMessage(CMIDI2_STATUS_CC + channel,
                                                CMIDI2_CC_DTE_LSB,
                                                (uint8_t) (data >> 18) & 0x7F),
                                    sampleNumber);
                        } break;
                        case CMIDI2_STATUS_NOTE_OFF:
                        case CMIDI2_STATUS_NOTE_ON: {
                            auto velocity16 = cmidi2_ump_get_midi2_note_velocity(ump);
                            auto velocity7 = static_cast<uint8_t>(velocity16 / 0x200);
                            juce_midi_messages.addEvent(
                                    MidiMessage(statusByte,
                                                cmidi2_ump_get_midi2_note_note(ump),
                                                statusCode == CMIDI2_STATUS_NOTE_ON && velocity16 > 0 && velocity7 == 0
                                                        ? static_cast<uint8_t>(1)
                                                        : velocity7),
                                    sampleNumber);
                            break;
                        }
                        case CMIDI2_STATUS_PAF:
                            juce_midi_messages.addEvent(
                                    MidiMessage(statusByte,
                                                cmidi2_ump_get_midi2_note_note(ump),
                                                (uint8_t) (cmidi2_ump_get_midi2_paf_data(ump) /
                                                           0x2000000)),
                                    sampleNumber);
                            break;
                        case CMIDI2_STATUS_CC:
                            juce_midi_messages.addEvent(
                                    MidiMessage(statusByte,
                                                cmidi2_ump_get_midi2_cc_index(ump),
                                                (uint8_t) (cmidi2_ump_get_midi2_cc_data(ump) /
                                                           0x2000000)),
                                    sampleNumber);
                            break;
                        case CMIDI2_STATUS_PROGRAM:
                            if (cmidi2_ump_get_midi2_program_options(ump) &
                                CMIDI2_PROGRAM_CHANGE_OPTION_BANK_VALID) {
                                juce_midi_messages.addEvent(
                                        MidiMessage(CMIDI2_STATUS_CC + channel,
                                                    CMIDI2_CC_BANK_SELECT,
                                                    cmidi2_ump_get_midi2_program_bank_msb(ump)),
                                        sampleNumber);
                                juce_midi_messages.addEvent(
                                        MidiMessage(CMIDI2_STATUS_CC + channel,
                                                    CMIDI2_CC_BANK_SELECT_LSB,
                                                    cmidi2_ump_get_midi2_program_bank_lsb(ump)),
                                        sampleNumber);
                            }
                            juce_midi_messages.addEvent(
                                    MidiMessage(statusByte,
                                                cmidi2_ump_get_midi2_program_program(ump)),
                                    sampleNumber);
                            break;
                        case CMIDI2_STATUS_CAF:
                            juce_midi_messages.addEvent(
                                    MidiMessage(statusByte,
                                                (uint8_t) (cmidi2_ump_get_midi2_caf_data(ump) /
                                                           0x2000000)),
                                    sampleNumber);
                            break;
                        case CMIDI2_STATUS_PITCH_BEND: {
                            auto data = cmidi2_ump_get_midi2_pitch_bend_data(ump);
                            juce_midi_messages.addEvent(
                                    MidiMessage(statusByte,
                                                (uint8_t) (data >> 18) & 0x7F,
                                                (uint8_t) (data >> 25) & 0x7F),
                                    sampleNumber);
                        } break;
                    }
                } break;
                case CMIDI2_MESSAGE_TYPE_SYSEX7: {
                    switch (statusCode) {
                        case CMIDI2_SYSEX_IN_ONE_UMP:
                        case CMIDI2_SYSEX_START:
                            sysex_buffer[0] = 0xF0;
                            sysex_offset = 1;
                            break;
                    }

                    auto sysex7U64 = cmidi2_ump_read_uint64_bytes(ump);
                    auto sysex7NumBytesInUmp = cmidi2_ump_get_sysex7_num_bytes(ump);
                    for (size_t i = 0; i < sysex7NumBytesInUmp; i++)
                        if (sysex_offset < sizeof(sysex_buffer))
                            sysex_buffer[sysex_offset++] = cmidi2_ump_get_byte_from_uint64(sysex7U64, 2 + i);

                    switch (statusCode) {
                        case CMIDI2_SYSEX_IN_ONE_UMP:
                        case CMIDI2_SYSEX_END:
                            if (sysex_offset < sizeof(sysex_buffer)) {
                                sysex_buffer[sysex_offset++] = 0xF7;
                                juce_midi_messages.addEvent(
                                        MidiMessage(sysex_buffer, sysex_offset),
                                        sampleNumber);
                            }
                            sysex_offset = 0;
                            break;
                    }
                    break;
                }
            }
        }
        return advance;
    }

    void processMidiOutputs(aap_buffer_t* buffer) {
        // This part is not really verified... we need some JUCE plugin that generates some outputs.
        if (aap_midi2_out_port < 0)
            return;

        if ((uint32_t) aap_midi2_out_port >= buffer->num_ports(buffer))
            return;

        void *dst = buffer->get_buffer(buffer, aap_midi2_out_port);
        auto outMidiBuf = (AAPMidiBufferHeader*) dst;
        auto umpDst = (cmidi2_ump*) ((uint8_t*) dst + sizeof(AAPMidiBufferHeader));

        // Fixed-size shared buffer: never write past it, and never memcpy a SysEx larger than the reassembly buffer.
        const int32_t umpCapacity = buffer->get_buffer_size(buffer, aap_midi2_out_port)
                                    - (int32_t) sizeof(AAPMidiBufferHeader);

        MidiBuffer::Iterator iterator{juce_midi_messages};
        const uint8_t *data;
        int32_t eventSize, eventPos, dstBufSize = 0;
        while (iterator.getNextEvent(data, eventSize, eventPos)) {
            if (data[eventPos] == 0xF0) {
                // sysex
                if (eventSize <= 0 || eventSize > (int32_t) sizeof(sysex_buffer))
                    continue;
                auto numPackets = cmidi2_ump_sysex7_get_num_packets(eventSize);
                if (dstBufSize + numPackets * 8 > umpCapacity)
                    break;
                memcpy(sysex_buffer, data + eventPos, eventSize);
                for (int i = 0; i < numPackets; i++) {
                    cmidi2_ump_write64(umpDst, cmidi2_ump_sysex7_get_packet_of(
                            0, i + 1 < numPackets ? 6 : eventSize % 6,
                            (void *) (data + eventPos + i * 6), i));
                    umpDst += 2;
                    dstBufSize += 8;
                }
            } else if (data[eventPos] > 0xF0) {
                if (dstBufSize + 4 > umpCapacity)
                    break;
                cmidi2_ump_write32(umpDst, cmidi2_ump_system_message(
                        0, data[eventPos],
                        eventSize > 1 ? data[eventPos + 1] : 0,
                        eventSize > 2 ? data[eventPos + 2] : 0));
                umpDst++;
                dstBufSize += 4;
            } else {
                if (dstBufSize + 4 > umpCapacity)
                    break;
                cmidi2_ump_write32(umpDst, cmidi2_ump_midi1_message(
                        0, data[eventPos] & 0xF0, data[eventPos] & 0xF,
                        eventSize > 1 ? data[eventPos + 1] : 0,
                        eventSize > 2 ? data[eventPos + 2] : 0));
                umpDst++;
                dstBufSize += 4;
            }
        }
        outMidiBuf->length = dstBufSize;
    }

    void clearMidiOutput(aap_buffer_t* buffer) {
        if (aap_midi2_out_port < 0)
            return;

        if ((uint32_t) aap_midi2_out_port >= buffer->num_ports(buffer))
            return;

        auto* outMidiBuf = (AAPMidiBufferHeader*) buffer->get_buffer(buffer, aap_midi2_out_port);
        outMidiBuf->length = 0;
    }

    void resetJuceChannels(aap_buffer_t *audioBuffer, int32_t frameCount) {
        auto numFrames = audioBuffer->num_frames(audioBuffer);
        if (frameCount > numFrames) {
            aap::a_log_f(AAP_LOG_LEVEL_ERROR, AAP_JUCE_TAG, "frameCount is bigger than numFrames from aap_buffer_t.");
            frameCount = numFrames;
        }

        // Channels without an AAP port buffer use (silent) scratch memory.
        memset(juce_scratch.get(), 0, sizeof(float) * (size_t) juce_num_channels * numFrames);
        for (int i = 0; i < juce_num_channels; i++)
            juce_channels[i] = juce_scratch.get() + (size_t) i * numFrames;
        // Assign JUCE out channel buffer ONLY IF it is not assigned for inputs.
        // To achieve that, first fill output buffer pointers, then overwrite by input buffer pointers.
        for (auto& m : audio_out_mappings)
            juce_channels[m.juce_channel] = (float*) audioBuffer->get_buffer(audioBuffer, m.aap_port);
        for (auto& m : audio_in_mappings)
            juce_channels[m.juce_channel] = (float*) audioBuffer->get_buffer(audioBuffer, m.aap_port);

        juce_audio_buffer = juce::AudioBuffer<float>(juce_channels, juce_num_channels, frameCount);
    }

    const char *AAP_JUCE_TRACE_SECTION_NAME = "aap-juce_process";
    const char *AAP_JUCE_DSP_TRACE_SECTION_NAME = "aap-juce_process_dsp";

    void process(aap_buffer_t *audioBuffer, int32_t frameCount, int64_t timeoutInNanoseconds) {
#if ANDROID
        struct timespec tsBegin, tsEnd;
        struct timespec tsDspBegin, tsDspEnd;
        if (ATrace_isEnabled()) {
            clock_gettime(CLOCK_REALTIME, &tsBegin);
            ATrace_beginSection(AAP_JUCE_TRACE_SECTION_NAME);
        }
#endif
        auto numFrames = audioBuffer->num_frames(audioBuffer);
        if (frameCount > numFrames) {
            aap::a_log_f(AAP_LOG_LEVEL_ERROR, AAP_JUCE_TAG, "frameCount is bigger than numFrames from aap_buffer_t.");
            frameCount = numFrames;
        }
        resetJuceChannels(audioBuffer, frameCount);

        auto nextPosition = play_head_position;
        // Without a MIDI input port there is no way to start the transport.
        const auto advance = aap_midi2_in_port >= 0
                ? processMidiInputs(audioBuffer, frameCount, nextPosition)
                : PlayHeadAdvance{};

        // process data by the JUCE plugin
#if ANDROID
        if (ATrace_isEnabled()) {
            clock_gettime(CLOCK_REALTIME, &tsDspBegin);
            ATrace_beginSection(AAP_JUCE_DSP_TRACE_SECTION_NAME);
        }
#endif

        juce_processor->processBlock(juce_audio_buffer, juce_midi_messages);

#if ANDROID
        if (ATrace_isEnabled()) {
            clock_gettime(CLOCK_REALTIME, &tsDspEnd);
            ATrace_setCounter(AAP_JUCE_DSP_TRACE_SECTION_NAME,
                              (tsDspEnd.tv_sec - tsDspBegin.tv_sec) * 1000000000 + tsDspEnd.tv_nsec - tsDspBegin.tv_nsec);
            ATrace_endSection();
        }
#endif

        play_head_position = nextPosition;
        const auto advancedSeconds = static_cast<double>(advance.frames) / sample_rate;
#if JUCEAAP_HAVE_AUDIO_PLAYHEAD_NEW_POSITION_INFO
        play_head_position.setTimeInSamples(play_head_position.getTimeInSamples().orFallback(0) + advance.frames);
        play_head_position.setTimeInSeconds(play_head_position.getTimeInSeconds().orFallback(0.0) + advancedSeconds);
        play_head_position.setPpqPosition(play_head_position.getPpqPosition().orFallback(0.0) + advance.quarterNotes);
#else
        play_head_position.timeInSamples += advance.frames;
        play_head_position.timeInSeconds += advancedSeconds;
        play_head_position.ppqPosition += advance.quarterNotes;
#endif

        clearMidiOutput(audioBuffer);

        // There isn't anything we can send to AAP MIDI2 output port if it does not exist, so far.
        if (juce_processor->producesMidi())
            processMidiOutputs(audioBuffer);
        flushParameterChanges(audioBuffer);

        // Output channels that JUCE processed in an input buffer (or in scratch) are copied back.
        for (auto& m : audio_out_mappings) {
            auto dst = (float*) audioBuffer->get_buffer(audioBuffer, m.aap_port);
            if (dst != juce_channels[m.juce_channel])
                memcpy(dst, juce_channels[m.juce_channel], frameCount * sizeof(float));
        }

#if ANDROID
        if (ATrace_isEnabled()) {
            clock_gettime(CLOCK_REALTIME, &tsEnd);
            ATrace_setCounter(AAP_JUCE_TRACE_SECTION_NAME,
                              (tsEnd.tv_sec - tsBegin.tv_sec) * 1000000000 + tsEnd.tv_nsec - tsBegin.tv_nsec);
            ATrace_endSection();
        }
#endif
    }

    void onDispose() {
        juce_channels.free();
    }

    size_t getStateSize() {
        return juceaap_callOnExistingMessageThreadIfNeeded([&] {
            MemoryBlock mb;
            mb.reset();
            juce_processor->getStateInformation(mb);
            return mb.getSize();
        });
    }

    void getState(aap_state_t *result) {
        juceaap_callOnExistingMessageThreadIfNeeded([&] {
            MemoryBlock mb;
            mb.reset();
            juce_processor->getStateInformation(mb);
            if (state.data == nullptr || state.data_size < mb.getSize()) {
                if (state.data != nullptr)
                    free((void *) state.data);
                state.data = calloc(mb.getSize(), 1);
            }
            state.data_size = mb.getSize();
            memcpy((void *) state.data, mb.begin(), mb.getSize());
            result->data_size = state.data_size;
            result->data = state.data;
        });
    }

    void setState(aap_state_t *input) {
        juceaap_callOnExistingMessageThreadIfNeeded([&] {
            auto oldValues = snapshotParameterValues();
            juce_processor->setStateInformation(input->data, input->data_size);
            enqueueChangedParameters(oldValues);
            last_parameter_values = snapshotParameterValues();
        });
    }

    int32_t getPresetCount() {
        return juceaap_callOnExistingMessageThreadIfNeeded([&] {
            return juce_processor->getNumPrograms();
        });
    }

    void getPreset(int32_t index, aap_preset_t* preset) {
        juceaap_callOnExistingMessageThreadIfNeeded([&] {
            preset->id = index;
            juce_processor->getProgramName(index).copyToUTF8(preset->name, AAP_PRESETS_EXTENSION_MAX_NAME_LENGTH);
        });
    }

    void setPresetIndex(int32_t index) {
        juceaap_callOnExistingMessageThreadIfNeeded([&] {
            juce_processor->setCurrentProgram(index);
        });
    }

    int32_t getAAPParameterCount() {
        return readParameterList([](const AAPParameterList& list) { return (int32_t) list.params.size(); });
    }
    aap_parameter_info_t getAAPParameterInfo(int index) {
        return readParameterList([index](const AAPParameterList& list) {
            return 0 <= index && index < (int) list.params.size() ? list.params[index] : aap_parameter_info_t{};
        });
    }
    AudioProcessorParameter* findJUCEParameter(int id) {
        for (auto p : juce_processor->getParameterTree().getParameters(true))
            if (p->getParameterIndex() == id)
                return p;
        return nullptr;
    }
    double getAAPParameterProperty(int32_t parameterId, int32_t propertyId) {
        auto info = readParameterList([parameterId](const AAPParameterList& list) {
            auto found = findAAPParameterInfoById(list, parameterId);
            return found ? std::optional<aap_parameter_info_t>{*found} : std::nullopt;
        });
        if (!info)
            return 0;
        switch (propertyId) {
            case AAP_PARAMETER_PROPERTY_MIN_VALUE:
                return info->min_value;
            case AAP_PARAMETER_PROPERTY_MAX_VALUE:
                return info->max_value;
            case AAP_PARAMETER_PROPERTY_DEFAULT_VALUE:
                return info->default_value;
            case AAP_PARAMETER_PROPERTY_IS_DISCRETE: {
                auto p = findJUCEParameter(parameterId);
                return p != nullptr && p->isDiscrete();
            }
            // JUCE does not have it (yet?)
            case AAP_PARAMETER_PROPERTY_PRIORITY:
                return 0;
        }
        return 0;
    }
    int32_t getAAPEnumerationCount(int32_t parameterId) {
        return readParameterList([parameterId](const AAPParameterList& list) {
            auto range = list.enumRanges.find(parameterId);
            return range != list.enumRanges.end() ? range->second.count : 0;
        });
    }
    aap_parameter_enum_t getAAPEnumeration(int32_t parameterId, int32_t enumIndex) {
        return readParameterList([parameterId, enumIndex](const AAPParameterList& list) {
            auto range = list.enumRanges.find(parameterId);
            if (range == list.enumRanges.end() || enumIndex < 0 || enumIndex >= range->second.count)
                return aap_parameter_enum_t{};
            return list.enums[range->second.start + enumIndex];
        });
    }

    AudioProcessor* getAudioProcessor() { return juce_processor; }
};

// AAP plugin API ----------------------------------------------------------------------

JuceAAPWrapper *getWrapper(AndroidAudioPlugin *plugin) {
    return (JuceAAPWrapper *) plugin->plugin_specific;
}

void juceaap_prepare(
        AndroidAudioPlugin *plugin,
        int32_t sampleRate,
        aap_buffer_t *audioBuffer) {
    getWrapper(plugin)->prepare(sampleRate, audioBuffer);
}

void juceaap_activate(AndroidAudioPlugin *plugin) {
    getWrapper(plugin)->activate();
}

void juceaap_deactivate(AndroidAudioPlugin *) {
}

void juceaap_process(
        AndroidAudioPlugin *plugin,
        aap_buffer_t *audioBuffer,
        int32_t frameCount,
        int64_t timeoutInNanoseconds) {
    getWrapper(plugin)->process(audioBuffer, frameCount, timeoutInNanoseconds);
}

// Extensions ----------------------------------------------------------------------

// state extension

size_t juceaap_get_state_size(aap_state_extension_t* ext, AndroidAudioPlugin* plugin) {
    return getWrapper(plugin)->getStateSize();
}

void juceaap_get_state(aap_state_extension_t* ext, AndroidAudioPlugin* plugin, aap_state_t *result) {
    getWrapper(plugin)->getState(result);
}

void juceaap_set_state(aap_state_extension_t* ext, AndroidAudioPlugin* plugin, aap_state_t *input) {
    getWrapper(plugin)->setState(input);
}

// presets extension

int32_t juce_aap_wrapper_get_preset_count(aap_presets_extension_t* ext, AndroidAudioPlugin* plugin) {
    auto wrapper = (JuceAAPWrapper*) plugin->plugin_specific;
    return wrapper->getPresetCount();
}

void juce_aap_wrapper_get_preset(aap_presets_extension_t* ext, AndroidAudioPlugin* plugin, int32_t index, aap_preset_t *preset, aapxs_completion_callback callback, void* callbackContext) {
    auto wrapper = (JuceAAPWrapper*) plugin->plugin_specific;
    wrapper->getPreset(index, preset);
    if (callback)
        callback(callbackContext, plugin);
}

void juce_aap_wrapper_set_preset_index(aap_presets_extension_t* ext, AndroidAudioPlugin* plugin, int32_t index) {
    auto wrapper = (JuceAAPWrapper*) plugin->plugin_specific;
    wrapper->setPresetIndex(index);
}

// parameters extension

int32_t juceaap_get_parameter_count(aap_parameters_extension_t* ext, AndroidAudioPlugin* plugin) {
    auto wrapper = (JuceAAPWrapper*) plugin->plugin_specific;
    return wrapper->getAAPParameterCount();
}

aap_parameter_info_t juceaap_get_parameter(aap_parameters_extension_t* ext, AndroidAudioPlugin* plugin, int32_t index) {
    auto wrapper = (JuceAAPWrapper*) plugin->plugin_specific;
    return wrapper->getAAPParameterInfo(index);
}

double juceaap_get_parameter_property(aap_parameters_extension_t* ext, AndroidAudioPlugin* plugin, int32_t parameterId, int32_t propertyId) {
    auto wrapper = (JuceAAPWrapper*) plugin->plugin_specific;
    return wrapper->getAAPParameterProperty(parameterId, propertyId);
}

int32_t juceaap_get_enumeration_count(aap_parameters_extension_t* ext, AndroidAudioPlugin* plugin, int32_t parameterId) {
    auto wrapper = (JuceAAPWrapper*) plugin->plugin_specific;
    return wrapper->getAAPEnumerationCount(parameterId);
}

aap_parameter_enum_t juceaap_get_enumeration(aap_parameters_extension_t* ext, AndroidAudioPlugin* plugin, int32_t parameterId, int32_t enumIndex) {
    auto wrapper = (JuceAAPWrapper*) plugin->plugin_specific;
    return wrapper->getAAPEnumeration(parameterId, enumIndex);
}

aap_plugin_info_t juceaap_get_plugin_info(AndroidAudioPlugin* plugin) {
    auto wrapper = (JuceAAPWrapper*) plugin->plugin_specific;
    auto* host = &wrapper->getHost();
    auto hostExt = (aap_host_plugin_info_extension_t*) host->get_extension(host, AAP_PLUGIN_INFO_EXTENSION_URI);
    return hostExt->get(hostExt, host, wrapper->getPluginId());
}

aap_parameters_extension_t parameters_ext{nullptr,
                                          juceaap_get_parameter_count,
                                          juceaap_get_parameter,
                                          juceaap_get_parameter_property,
                                          juceaap_get_enumeration_count,
                                          juceaap_get_enumeration
                                          };

std::map<AndroidAudioPlugin *, std::unique_ptr<aap_state_extension_t>> state_ext_map{};
std::map<AndroidAudioPlugin *, std::unique_ptr<aap_presets_extension_t>> presets_ext_map{};

int32_t juceaap_get_bus_count(aap_buses_extension_t* ext, AndroidAudioPlugin* plugin,
                              aap_bus_kind kind, aap_port_direction direction) {
    auto wrapper = (JuceAAPWrapper*) plugin->plugin_specific;
    return kind == AAP_BUS_KIND_AUDIO ? wrapper->getAudioBusCount(direction == AAP_PORT_DIRECTION_INPUT) : 0;
}

aap_bus_info_t juceaap_get_bus(aap_buses_extension_t* ext, AndroidAudioPlugin* plugin,
                               aap_bus_kind kind, aap_port_direction direction, int32_t index) {
    auto wrapper = (JuceAAPWrapper*) plugin->plugin_specific;
    return kind == AAP_BUS_KIND_AUDIO ? wrapper->getAudioBus(direction == AAP_PORT_DIRECTION_INPUT, index) : aap_bus_info_t{};
}

bool juceaap_apply_bus_layout(aap_buses_extension_t* ext, AndroidAudioPlugin* plugin,
                              const aap_bus_layout_request_t* request) {
    auto wrapper = (JuceAAPWrapper*) plugin->plugin_specific;
    return wrapper->applyAudioBusLayout(*request);
}

bool juceaap_is_bus_layout_supported(aap_buses_extension_t* ext, AndroidAudioPlugin* plugin, const aap_bus_layout_request_t* request) {
    auto wrapper = (JuceAAPWrapper*) plugin->plugin_specific;
    return wrapper->isAudioBusLayoutSupported(*request);
}

bool juceaap_set_bus_enabled(aap_buses_extension_t* ext, AndroidAudioPlugin* plugin, uint32_t busId, bool enabled) {
    auto wrapper = (JuceAAPWrapper*) plugin->plugin_specific;
    return wrapper->setAudioBusEnabled(busId, enabled);
}

aap_buses_extension_t buses_ext{nullptr,
                                juceaap_get_bus_count,
                                juceaap_get_bus,
                                juceaap_set_bus_enabled,
                                juceaap_apply_bus_layout,
                                juceaap_is_bus_layout_supported};

aap_offline_rendering_result_t juceaap_set_offline_mode(aap_offline_rendering_extension_t* ext, AndroidAudioPlugin* plugin,
                                                        aap_offline_rendering_mode_t mode) {
    auto wrapper = (JuceAAPWrapper*) plugin->plugin_specific;
    wrapper->setOfflineMode(mode == AAP_OFFLINE_RENDERING_MODE_OFFLINE);
    return AAP_OFFLINE_RENDERING_RESULT_OK;
}

bool juceaap_is_realtime_processing_required(aap_offline_rendering_extension_t* ext, AndroidAudioPlugin* plugin) {
    return false;
}

aap_offline_rendering_extension_t offline_rendering_ext{nullptr,
                                                        juceaap_set_offline_mode,
                                                        juceaap_is_realtime_processing_required};

double juceaap_get_tail_length_in_seconds(aap_tail_extension_t* ext, AndroidAudioPlugin* plugin) {
    return ((JuceAAPWrapper*) plugin->plugin_specific)->getTailLengthInSeconds();
}

aap_tail_extension_t tail_ext{nullptr, juceaap_get_tail_length_in_seconds};

int32_t juceaap_get_latency_in_samples(aap_latency_extension_t* ext, AndroidAudioPlugin* plugin) {
    return ((JuceAAPWrapper*) plugin->plugin_specific)->getLatencyInSamples();
}

aap_latency_extension_t latency_ext{nullptr, juceaap_get_latency_in_samples};

void* juceaap_get_extension(AndroidAudioPlugin *plugin, const char *uri) {
    if (strcmp(uri, AAP_PARAMETERS_EXTENSION_URI) == 0) {
        return &parameters_ext;
    }
    if (strcmp(uri, AAP_BUSES_EXTENSION_URI) == 0) {
        return &buses_ext;
    }
    if (strcmp(uri, AAP_OFFLINE_RENDERING_EXTENSION_URI) == 0) {
        return &offline_rendering_ext;
    }
    if (strcmp(uri, AAP_TAIL_EXTENSION_URI) == 0) {
        return &tail_ext;
    }
    if (strcmp(uri, AAP_LATENCY_EXTENSION_URI) == 0) {
        return &latency_ext;
    }
    if (strcmp(uri, AAP_STATE_EXTENSION_URI) == 0) {
        if (!state_ext_map[plugin]) {
            aap_state_extension_t newInstance{nullptr,
                                              juceaap_get_state_size,
                                              juceaap_get_state,
                                              juceaap_set_state};

            state_ext_map[plugin] = std::make_unique<aap_state_extension_t>(newInstance);
        }
        return state_ext_map[plugin].get();
    }
    if (strcmp(uri, AAP_PRESETS_EXTENSION_URI) == 0) {
        if (!presets_ext_map[plugin]) {
            aap_presets_extension_t newInstance{nullptr,
                                                juce_aap_wrapper_get_preset_count,
                                                juce_aap_wrapper_get_preset,
                                                juce_aap_wrapper_set_preset_index};

            presets_ext_map[plugin] = std::make_unique<aap_presets_extension_t>(newInstance);
        }
        return presets_ext_map[plugin].get();
    }
    return nullptr;
}

// Plugin factory -------------------------------------------------------------------

AndroidAudioPlugin *juceaap_instantiate(
        AndroidAudioPluginFactory *pluginFactory,
        const char *pluginUniqueId,
        AndroidAudioPluginHost *host) {
    auto *ret = new AndroidAudioPlugin();
    auto *ctx = new JuceAAPWrapper(ret, pluginUniqueId, host);

    ret->plugin_specific = ctx;

    ret->prepare = juceaap_prepare;
    ret->activate = juceaap_activate;
    ret->process = juceaap_process;
    ret->deactivate = juceaap_deactivate;
    ret->get_extension = juceaap_get_extension;
    ret->get_plugin_info = juceaap_get_plugin_info;

    return ret;
}

void juceaap_release(
        AndroidAudioPluginFactory *pluginFactory,
        AndroidAudioPlugin *instance) {
    auto ctx = getWrapper(instance);
    if (ctx != nullptr) {
        ctx->onDispose();
        delete ctx;
        instance->plugin_specific = nullptr;
    }
    presets_ext_map.erase(instance);
    state_ext_map.erase(instance);
    delete instance;
}

struct AndroidAudioPluginFactory juceaap_factory{
        juceaap_instantiate,
        juceaap_release,
        nullptr
};

JNIEXPORT extern "C" AndroidAudioPluginFactory *GetJuceAAPFactory() {
    return &juceaap_factory;
}

extern "C"
JNIEXPORT void JNICALL
Java_org_androidaudioplugin_juce_JuceAudioProcessorEditorView_addAndroidComponentPeerViewTo(
        JNIEnv *env, jclass clazz, jlong pluginServiceNative, jstring plugin_id, jint instanceId,
        jobject parentLinearLayout) {
    // It may be another JUCE plugin library's copy of this function (see JuceAAPAndroidViewSupport).
    // Do not touch JUCE here; the instance does it in its own library.
    auto service = (aap::PluginService *) pluginServiceNative;
    auto instance = service->getLocalInstance(instanceId);
    auto plugin = instance->getPlugin();
    JuceAAPAndroidViewSupport* view = (JuceAAPWrapper*) plugin->plugin_specific;
    view->addAndroidView(parentLinearLayout);
}

extern "C"
JNIEXPORT void JNICALL
Java_org_androidaudioplugin_juce_JuceAudioProcessorEditorView_removeAndroidComponentPeerViewFrom(
        JNIEnv *env, jclass clazz, jlong pluginServiceNative, jstring plugin_id, jint instanceId,
        jobject parentLinearLayout) {
    // It may be another JUCE plugin library's copy of this function (see JuceAAPAndroidViewSupport).
    // Do not touch JUCE here; the instance does it in its own library.
    // The UI session may outlive the plugin instance (or even the service).
    auto service = (aap::PluginService *) pluginServiceNative;
    auto instance = service ? service->getLocalInstance(instanceId) : nullptr;
    auto plugin = instance ? instance->getPlugin() : nullptr;
    JuceAAPAndroidViewSupport* view = plugin ? (JuceAAPWrapper*) plugin->plugin_specific : nullptr;
    if (view != nullptr)
        view->removeAndroidView(parentLinearLayout);
}

extern "C"
JNIEXPORT jintArray JNICALL
Java_org_androidaudioplugin_juce_JuceAudioPluginViewFactory_getPreferredSize(
        JNIEnv *env, jclass clazz, jlong pluginServiceNative, jstring plugin_id, jint instanceId) {
    // It may be another JUCE plugin library's copy of this function (see JuceAAPAndroidViewSupport).
    // Do not touch JUCE here; the instance does it in its own library.
    auto service = (aap::PluginService *) pluginServiceNative;
    auto instance = service->getLocalInstance(instanceId);
    auto plugin = instance->getPlugin();
    JuceAAPAndroidViewSupport* view = (JuceAAPWrapper*) plugin->plugin_specific;

    int width = 0;
    int height = 0;
    if (view != nullptr)
        view->getAndroidViewPreferredSize(width, height);

    jint values[2] = {width, height};
    auto result = env->NewIntArray(2);
    env->SetIntArrayRegion(result, 0, 2, values);
    return result;
}
