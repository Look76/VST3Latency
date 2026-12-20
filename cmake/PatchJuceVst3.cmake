# Compatibility patch for the pinned JUCE 8.0.8 host in VST3 Latency.
set(path "${SOURCE_DIR}/modules/juce_audio_processors/format_types/juce_VST3PluginFormat.cpp")
file(READ "${path}" code)
string(REPLACE "\r\n" "\n" code "${code}")
if(code MATCHES "latencyScanTrace")
    return()
endif()
function(replace_checked before after)
    string(FIND "${code}" "${before}" offset)
    if(offset LESS 0)
        message(FATAL_ERROR "Unexpected JUCE VST3 source; review metadata scan patch before updating JUCE.")
    endif()
    string(REPLACE "${before}" "${after}" updated "${code}")
    set(code "${updated}" PARENT_SCOPE)
endfunction()
replace_checked([====[namespace juce
{

// UB Sanitizer]====]
[====[namespace latencyScanTrace { void stage (const char*, int); }

namespace juce
{

// UB Sanitizer]====])
replace_checked([====[    static std::vector<PluginDescription> findDescriptionsSlow (VST3HostContext& host,
                                                                IPluginFactory& factory,
                                                                const File& file)
    {
        std::vector<PluginDescription> result;

        StringArray foundNames;
        PFactoryInfo factoryInfo;
        factory.getFactoryInfo (&factoryInfo);
        auto companyName = toString (factoryInfo.vendor).trim();

        auto numClasses = factory.countClasses();

        // Every ARA::IMainFactory must have a matching IComponent.
        // The match is determined by the two classes having the same name.
        std::unordered_set<String> araMainFactoryClassNames;

       #if JUCE_PLUGINHOST_ARA && (JUCE_MAC || JUCE_WINDOWS || JUCE_LINUX)
        for (Steinberg::int32 i = 0; i < numClasses; ++i)
        {
            PClassInfo info;
            factory.getClassInfo (i, &info);
            if (std::strcmp (info.category, kARAMainFactoryClass) == 0)
                araMainFactoryClassNames.insert (info.name);
        }
       #endif

        for (Steinberg::int32 i = 0; i < numClasses; ++i)
        {
            PClassInfo info;
            factory.getClassInfo (i, &info);

            if (std::strcmp (info.category, kVstAudioEffectClass) != 0)
                continue;

            const String name (toString (info.name).trim());

            if (foundNames.contains (name, true))
                continue;

            std::unique_ptr<PClassInfo2> info2;
            std::unique_ptr<PClassInfoW> infoW;

            {
                VSTComSmartPtr<IPluginFactory2> pf2;
                VSTComSmartPtr<IPluginFactory3> pf3;

                if (pf2.loadFrom (&factory))
                {
                    info2.reset (new PClassInfo2());
                    pf2->getClassInfo2 (i, info2.get());
                }

                if (pf3.loadFrom (&factory))
                {
                    infoW.reset (new PClassInfoW());
                    pf3->getClassInfoUnicode (i, infoW.get());
                }
            }

            foundNames.add (name);

            PluginDescription desc;

            {
                VSTComSmartPtr<Vst::IComponent> component;

                if (component.loadFrom (&factory, info.cid))
                {
                    if (component->initialize (host.getFUnknown()) == kResultOk)
                    {
                        auto numInputs  = getNumSingleDirectionChannelsFor (component.get(), Direction::input);
                        auto numOutputs = getNumSingleDirectionChannelsFor (component.get(), Direction::output);

                        createPluginDescription (desc, file, companyName, name,
                                                 info, info2.get(), infoW.get(), numInputs, numOutputs);

                        component->terminate();
                    }
                    else
                    {
                        jassertfalse;
                    }
                }
                else
                {
                    jassertfalse;
                }
            }

            if (araMainFactoryClassNames.find (name) != araMainFactoryClassNames.end())
                desc.hasARAExtension = true;

            if (desc.uniqueId != 0)
                result.push_back (desc);
        }

        return result;
    }
]====]
[====[    static std::vector<PluginDescription> findDescriptionsSlow (VST3HostContext& host,
                                                                IPluginFactory& factory,
                                                                const File& file)
    {
        std::vector<PluginDescription> result;
        VSTComSmartPtr<IPluginFactory2> pf2;
        VSTComSmartPtr<IPluginFactory3> pf3;
        pf2.loadFrom (&factory);
        pf3.loadFrom (&factory);
        if (pf3 != nullptr)
        {
            ::latencyScanTrace::stage ("setHostContext", -1);
            pf3->setHostContext (host.getFUnknown());
        }

        PFactoryInfo factoryInfo{};
        ::latencyScanTrace::stage ("getFactoryInfo", -1);
        factory.getFactoryInfo (&factoryInfo);
        const auto vendor = toString (factoryInfo.vendor).trim();
        ::latencyScanTrace::stage ("countClasses", -1);
        const auto numClasses = factory.countClasses();

        struct Entry { int index; PClassInfo info; };
        std::vector<Entry> effects;
        StringArray araNames;
        for (int i = 0; i < numClasses; ++i)
        {
            ::latencyScanTrace::stage ("getClassInfo", i);
            PClassInfo info{};
            if (factory.getClassInfo (i, &info) != kResultOk)
                continue;
            if (std::strcmp (info.category, kVstAudioEffectClass) == 0)
                effects.push_back ({ i, info });
            else if (std::strcmp (info.category, "ARA Main Factory Class") == 0)
                araNames.addIfNotAlreadyThere (toString (info.name).trim());
        }

        for (const auto& entry : effects)
        {
            ::latencyScanTrace::stage ("readEffectMetadata", entry.index);
            PClassInfo2 info2{};
            PClassInfoW infoW{};
            auto* extended = pf2 != nullptr && pf2->getClassInfo2 (entry.index, &info2) == kResultOk ? &info2 : nullptr;
            auto* unicode = pf3 != nullptr && pf3->getClassInfoUnicode (entry.index, &infoW) == kResultOk ? &infoW : nullptr;
            const auto name = toString (entry.info.name).trim();
            PluginDescription description;
            // Deliberately do not instantiate here. The latency worker measures each class separately.
            createPluginDescription (description, file, vendor, name, entry.info, extended, unicode, 0, 0);
            description.hasARAExtension = araNames.contains (name);
            result.push_back (std::move (description));
        }
        if (result.empty())
            ::latencyScanTrace::stage (numClasses == 0 ? "factoryReturnedZeroClasses" : "noAudioEffectClasses", -1);

        return result;
    }
]====])
replace_checked([====[    if (const auto fast = DescriptionLister::findDescriptionsFast (File (fileOrIdentifier)); ! fast.empty())
    {
        for (const auto& d : fast)]====]
[====[    ::latencyScanTrace::stage ("moduleinfo", -1);
    if (const auto fast = DescriptionLister::findDescriptionsFast (File (fileOrIdentifier)); ! fast.empty())
    {
        ::latencyScanTrace::stage ("manifestMetadata", -1);
        for (const auto& d : fast)]====])
replace_checked([====[        auto handle = RefCountedDllHandle::getHandle (file);

        if (handle == nullptr)
            continue;

        auto pluginFactory = handle->getPluginFactory();

        if (pluginFactory == nullptr)
            continue;

        auto host = addVSTComSmartPtrOwner (new VST3HostContext());]====]
[====[        ::latencyScanTrace::stage ("openModule", -1);
        auto handle = RefCountedDllHandle::getHandle (file);

        if (handle == nullptr)
        {
            ::latencyScanTrace::stage ("moduleLoadFailed", -1);
            continue;
        }

        ::latencyScanTrace::stage ("GetPluginFactory", -1);
        auto pluginFactory = handle->getPluginFactory();

        if (pluginFactory == nullptr)
        {
            ::latencyScanTrace::stage ("noPluginFactory", -1);
            continue;
        }

        auto host = addVSTComSmartPtrOwner (new VST3HostContext());]====])
replace_checked([====[    if (! File (fileOrIdentifier).existsAsFile())
    {
        StringArray files;]====]
[====[    if (! File (fileOrIdentifier).existsAsFile())
    {
        const File bundle (fileOrIdentifier);
       #if JUCE_ARM
        auto architecture = "arm64-win";
       #elif JUCE_64BIT
        auto architecture = "x86_64-win";
       #else
        auto architecture = "x86-win";
       #endif
        const auto standardBinary = bundle.getChildFile ("Contents").getChildFile (architecture)
                                          .getChildFile (bundle.getFileName());
        if (standardBinary.existsAsFile())
            return { standardBinary.getFullPathName() };
        StringArray files;]====])
file(WRITE "${path}" "${code}")
