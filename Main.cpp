#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_gui_basics/juce_gui_basics.h>

#if JUCE_MAC && (defined(__aarch64__) || defined(__arm64__))
 #include <CoreFoundation/CoreFoundation.h>
#endif

#if JUCE_WINDOWS
 #ifndef NOMINMAX
  #define NOMINMAX 1
 #endif
 #include <windows.h>
 #include <shellapi.h>
 #include "VST3LatencyIconData.h"
#endif
#include <algorithm>
#include <array>
#include <chrono>
#include <functional>
#include <future>
#include <iterator>
#include <map>
#include <utility>
#include <vector>

#include "WavesInventory.h"

namespace latencyScanTrace
{
    thread_local std::function<void(const char*, int)> callback;

    void stage(const char* operation, int index)
    {
        if (callback)
            callback(operation, index);
    }
}

namespace {
juce::String utf8(const char* value) { return juce::String::fromUTF8(value); }

void applyWindowsAppIcon(juce::DocumentWindow& window)
{
   #if JUCE_WINDOWS
    const auto icon = juce::ImageCache::getFromMemory(VST3LatencyIconData::AppIcon_png,
                                                      VST3LatencyIconData::AppIcon_pngSize);
    if (icon.isValid())
    {
        window.setIcon(icon);
        if (auto* peer = window.getPeer())
            peer->setIcon(icon);
    }
   #else
    juce::ignoreUnused(window);
   #endif
}

constexpr std::array<int, 2> rates { 44100, 88200 };
constexpr auto ratePlan = "44100,88200";
constexpr int latencyColumn = 4;
constexpr auto cacheTag = "vst3LatencyCache2";

juce::String rateLabel(size_t index)
{
    const int hz = rates[index];
    const auto number = hz % 1000 == 0 ? juce::String(hz / 1000)
                                      : juce::String(hz / 1000.0, 1).replaceCharacter('.', ',');
    return number + utf8(" кГц");
}

juce::int64 latencyHundredths(int samples, size_t rate)
{
    return samples < 0 ? -1 : (static_cast<juce::int64>(samples) * 100000 + rates[rate] / 2) / rates[rate];
}

juce::String latencyText(int samples, size_t rate)
{
    const auto value = latencyHundredths(samples, rate);
    if (value < 0)
        return {};
    return juce::String(value / 100) + "." + juce::String(value % 100).paddedLeft('0', 2);
}
constexpr int blockSize = 512;
constexpr auto workerFlag = "--scan-bundle";

bool writeCheckpoint(const juce::File& destination, const juce::XmlElement& xml)
{
    juce::TemporaryFile temporary(destination);
    return xml.writeTo(temporary.getFile()) && temporary.overwriteTargetFileWithTemporary();
}

bool isKnownAaraOnly(const juce::String& path)
{
    // This RX component is published as the Spectral Editor ARA extension.
    return juce::File(path).getFileNameWithoutExtension().equalsIgnoreCase("RX 11 Spectral Editor");
}

bool isKnownCr8iveStartupCrash(const juce::File& bundle)
{
   #if JUCE_MAC && (defined(__aarch64__) || defined(__arm64__))
    if (!bundle.getFileNameWithoutExtension().containsIgnoreCase("The Compressor Code"))
        return false;
    const auto plist = bundle.getChildFile("Contents").getChildFile("Info.plist");
    if (!plist.existsAsFile() || plist.getSize() > 262144)
        return false;

    juce::MemoryBlock bytes;
    if (!plist.loadFileAsData(bytes) || bytes.getSize() == 0 || bytes.getSize() > 262144)
        return false;

    const auto data = CFDataCreate(kCFAllocatorDefault,
        static_cast<const UInt8*>(bytes.getData()), static_cast<CFIndex>(bytes.getSize()));
    if (data == nullptr)
        return false;
    const auto propertyList = CFPropertyListCreateWithData(kCFAllocatorDefault, data,
        kCFPropertyListImmutable, nullptr, nullptr);
    CFRelease(data);
    if (propertyList == nullptr)
        return false;

    bool affected = false;
    if (CFGetTypeID(propertyList) == CFDictionaryGetTypeID())
    {
        const auto info = static_cast<CFDictionaryRef>(propertyList);
        const auto matches = [&](CFStringRef key, CFStringRef expected)
        {
            const auto value = CFDictionaryGetValue(info, key);
            return value != nullptr && CFGetTypeID(value) == CFStringGetTypeID()
                && CFStringCompare(static_cast<CFStringRef>(value), expected, kCFCompareCaseInsensitive)
                   == kCFCompareEqualTo;
        };
        affected = matches(CFSTR("CFBundleIdentifier"), CFSTR("com.Cr8iveAudio.TheCompressorCode"))
            && matches(CFSTR("CFBundleShortVersionString"), CFSTR("1.0.0"));
        if (!affected && CFDictionaryGetValue(info, CFSTR("CFBundleShortVersionString")) == nullptr)
            affected = matches(CFSTR("CFBundleIdentifier"), CFSTR("com.Cr8iveAudio.TheCompressorCode"))
                && matches(CFSTR("CFBundleVersion"), CFSTR("1.0.0"));
    }
    CFRelease(propertyList);
    return affected;
   #else
    juce::ignoreUnused(bundle);
    return false;
   #endif
}

bool hasActiveMeasurement(const juce::XmlElement& xml)
{
    const int next = xml.getIntAttribute("next", -1);
    return xml.hasTagName("scan") && xml.getStringAttribute("phase") == "measuring"
        && xml.getBoolAttribute("active") && next >= 0
        && next < xml.getNumChildElements() * static_cast<int>(rates.size());
}

class BundleScanner final : private juce::Timer
{
public:
    BundleScanner(juce::String modulePath, juce::File destination,
                  juce::String signature = {}, bool skipActiveMeasurement = true)
        : path(std::move(modulePath)), result(std::move(destination)),
          sourceSignature(std::move(signature)), skipActive(skipActiveMeasurement)
    {
        startTimer(1);
    }

private:
    void finish(int exitCode)
    {
        stopTimer();
        auto* app = juce::JUCEApplication::getInstance();
        app->setApplicationReturnValue(exitCode);
        app->quit();
    }

    bool checkpoint()
    {
        if (writeCheckpoint(result, *output))
            return true;
        finish(1);
        return false;
    }

    void markFailure(juce::XmlElement& row, size_t rate, const juce::String& reason)
    {
        output->setAttribute("errors", output->getIntAttribute("errors") + 1);
        row.setAttribute("diagnostic", row.getStringAttribute("diagnostic")
            + rateLabel(rate) + ": " + reason.substring(0, 250) + "\n");
    }

    void initialiseBundle()
    {
        const juce::File module(path);
        const bool waveShell = wavesInventory::isShell(module);
        const auto inventory = waveShell ? wavesInventory::read(module) : wavesInventory::Inventory{};
        auto saved = juce::parseXML(result);
        bool resumeWave = false;
        if (waveShell && saved != nullptr && saved->hasTagName("scan")
            && inventory.bundles > 0 && saved->getStringAttribute("wavesInventory") == inventory.fingerprint
            && saved->getStringAttribute("sourceSignature") == sourceSignature
            && saved->getStringAttribute("ratePlan") == ratePlan
            && saved->getStringAttribute("sourcePath") == path)
        {
            const auto phase = saved->getStringAttribute("phase");
            const int cursor = saved->getIntAttribute("next", -1);
            const int total = saved->getNumChildElements() * static_cast<int>(rates.size());
            if (phase == "done" && total > 0 && cursor == total)
            {
                finish(0);
                return;
            }
            resumeWave = phase == "measuring" && total > 0 && cursor >= 0 && cursor <= total;
        }
        if (resumeWave || (!waveShell && saved != nullptr && hasActiveMeasurement(*saved)))
        {
            output = std::move(saved);
            if (skipActive && hasActiveMeasurement(*output))
            {
                const int task = output->getIntAttribute("next");
                auto* row = output->getChildElement(task / static_cast<int>(rates.size()));
                markFailure(*row, static_cast<size_t>(task) % rates.size(),
                            utf8("Предыдущий замер прервался; частота пропущена."));
                output->setAttribute("interrupted", output->getIntAttribute("interrupted") + 1);
                output->setAttribute("next", task + 1);
            }
            output->setAttribute("active", false);
            checkpoint();
            return;
        }

        output = std::make_unique<juce::XmlElement>("scan");
        output->setAttribute("sourceSignature", sourceSignature);
        output->setAttribute("ratePlan", ratePlan);
        output->setAttribute("sourcePath", path);
        output->setAttribute("phase", "enumerating");
        if (isKnownCr8iveStartupCrash(module))
        {
            auto* row = output->createNewChildElement("plugin");
            row->setAttribute("name", "The Compressor Code");
            row->setAttribute("vendor", "Cr8ive Audio");
            row->setAttribute("diagnostic", utf8("Задержка не замерена: версия 1.0.0 аварийно завершает сканер на Apple Silicon."));
            output->setAttribute("phase", "compatibility-skip");
            if (checkpoint())
                finish(0);
            return;
        }
        if (isKnownAaraOnly(path))
        {
            auto* row = output->createNewChildElement("plugin");
            row->setAttribute("name", juce::File(path).getFileNameWithoutExtension());
            row->setAttribute("vendor", "iZotope");
            row->setAttribute("category", "ARA");
            row->setAttribute("diagnostic", utf8("Требуется ARA-хост. Задержка здесь не замеряется."));
            output->setAttribute("phase", "ara-only");
            if (checkpoint())
                finish(0);
            return;
        }
        if (waveShell)
        {
            output->setAttribute("wavesInventory", inventory.fingerprint);
            output->setAttribute("wavesFolder", inventory.directory.getFullPathName());
            if (inventory.bundles == 0)
            {
                const auto message = inventory.directory != juce::File()
                    ? utf8("В папке Waves нет установленных пакетов .bundle")
                    : inventory.ambiguous
                        ? utf8("Не удалось определить версию WaveShell для списка установленных плагинов")
                        : inventory.version > 0
                            ? utf8("Не найдена папка Waves Plug-Ins V") + juce::String(inventory.version)
                            : utf8("Не найдена папка с установленными плагинами Waves");
                output->setAttribute("wavesMessage", message);
                output->setAttribute("phase", "waves-filtered");
                if (checkpoint())
                    finish(0);
                return;
            }
        }
        if (!checkpoint())
            return;

        juce::OwnedArray<juce::PluginDescription> types;
        struct ClearTrace { ~ClearTrace() { latencyScanTrace::callback = {}; } };
        {
            const ClearTrace clearTrace;
            latencyScanTrace::callback = [this](const char* operation, int index)
            {
                output->setAttribute("enumerationStage", operation);
                output->setAttribute("enumerationIndex", index);
                writeCheckpoint(result, *output);
            };
            format.findAllTypesForFile(types, path);
        }
        juce::StringArray unmatched;
        int skipped = 0;
        for (const auto* type : types)
        {
            if (waveShell && !inventory.contains(type->name) && !inventory.contains(type->descriptiveName))
            {
                if (unmatched.size() < 8 && type->name.isNotEmpty())
                    unmatched.addIfNotAlreadyThere(type->name);
                ++skipped;
                continue;
            }

            auto* row = output->createNewChildElement("plugin");
            row->setAttribute("name", type->name);
            row->setAttribute("vendor", type->manufacturerName);
            row->setAttribute("category", type->category);
            row->addChildElement(type->createXml().release());
        }

        output->setAttribute("next", 0);
        const bool haveEffects = output->getNumChildElements() > 0;
        if (waveShell && skipped > 0)
        {
            output->setAttribute("wavesSkipped", skipped);
            output->setAttribute("wavesExamples", unmatched.joinIntoString(", "));
        }
        const bool noneMatched = waveShell && !types.isEmpty() && !haveEffects;
        if (noneMatched)
            output->setAttribute("wavesMessage", utf8("WaveShell не вернул эффектов, совпадающих с установленными пакетами"));
        output->setAttribute("phase", haveEffects ? "measuring" : noneMatched ? "waves-filtered" : "empty");
        if (checkpoint() && !haveEffects)
            finish(0);
    }

    void timerCallback() override
    {
        if (output == nullptr)
        {
            initialiseBundle();
            return;
        }

        const int task = output->getIntAttribute("next");
        const int total = output->getNumChildElements() * static_cast<int>(rates.size());
        if (task >= total)
        {
            output->setAttribute("phase", "done");
            if (checkpoint())
                finish(0);
            return;
        }

        const size_t rate = static_cast<size_t>(task) % rates.size();
        auto* row = output->getChildElement(task / static_cast<int>(rates.size()));
        output->setAttribute("active", true);
        if (!checkpoint())
            return;

        juce::PluginDescription type;
        juce::String error;
        try
        {
            if (const auto* descriptor = row->getFirstChildElement(); descriptor != nullptr && type.loadFromXml(*descriptor))
            {
                auto instance = static_cast<juce::AudioPluginFormat&>(format)
                                    .createInstanceFromDescription(type, rates[rate], blockSize, error);
                if (instance != nullptr)
                {
                    instance->prepareToPlay(rates[rate], blockSize);
                    row->setAttribute("hz" + juce::String(rates[rate]), instance->getLatencySamples());
                    instance->releaseResources();
                }
                else if (error.isEmpty())
                    error = utf8("Не удалось создать экземпляр.");
            }
            else
                error = utf8("Не удалось прочитать описание плагина.");
        }
        catch (...)
        {
            error = utf8("Исключение при замере.");
        }
        if (error.isNotEmpty())
            markFailure(*row, rate, error);

        output->setAttribute("next", task + 1);
        output->setAttribute("active", false);
        checkpoint();
    }

    juce::String path;
    juce::File result;
    juce::String sourceSignature;
    bool skipActive;
    juce::VST3PluginFormat format;
    std::unique_ptr<juce::XmlElement> output;
};

struct Row
{
    juce::String name, vendor, category, path;
    std::array<int, rates.size()> samples {};
    juce::String diagnostic;
};

juce::String cleanCategory(juce::String category)
{
    category = category.trim();
    return category.startsWithIgnoreCase("Fx|") ? category.substring(3).trim() : category;
}

bool matchesFilters(const Row& row, const std::array<juce::String, 3>& queries,
                    const std::array<bool, 3>& chosen = {})
{
    const auto matches = [&](const juce::String& value, size_t i)
    {
        if (queries[i].isEmpty())
            return true;
        return chosen[i] ? value.equalsIgnoreCase(queries[i]) : value.containsIgnoreCase(queries[i]);
    };
    return matches(row.name, 0) && matches(row.vendor, 1) && matches(row.category, 2);
}

constexpr int maxSuggestions = 7;

juce::StringArray completeFilter(const std::vector<Row>& rows, int column, const juce::String& prefix)
{
    juce::StringArray values;
    if (prefix.isEmpty() || (column != 1 && column != 2))
        return values;
    for (const auto& row : rows)
    {
        const auto& value = column == 1 ? row.vendor : row.category;
        if (value.startsWithIgnoreCase(prefix))
            values.addIfNotAlreadyThere(value, true);
    }
    values.sort(true);
    while (values.size() > maxSuggestions)
        values.remove(values.size() - 1);
    return values;
}

juce::String rowCountText(int visible, int total)
{
    return utf8("Показано ") + juce::String(visible) + utf8(" из ") + juce::String(total);
}

juce::File pluginCacheFile()
{
   #if JUCE_WINDOWS
    return juce::File::getSpecialLocation(juce::File::windowsLocalAppData)
        .getChildFile("VST3 Latency").getChildFile("scan-cache.xml");
   #else
    return juce::File::getSpecialLocation(juce::File::userHomeDirectory)
        .getChildFile("Library/Application Support/VST3 Latency/scan-cache.xml");
   #endif
}
}

#include "Export.h"

namespace {
juce::String bundleSignature(const juce::File& bundle)
{
    juce::StringArray metadata;
    const auto record = [&](const juce::File& file)
    {
        metadata.add(file.getRelativePathFrom(bundle) + "\t"
                     + juce::String(file.getSize()) + "\t"
                     + juce::String(file.getLastModificationTime().toMilliseconds()));
    };
    record(bundle);
    for (const auto& entry : juce::RangedDirectoryIterator(
             bundle, true, "*", juce::File::findFiles, juce::File::FollowSymlinks::noCycles))
        record(entry.getFile());
    if (wavesInventory::isShell(bundle))
    {
        const auto inventory = wavesInventory::read(bundle);
        // Installing or removing a Waves bundle must invalidate a cached WaveShell even if its binary did not change.
        metadata.add("waves-installed-v1|" + inventory.fingerprint);
    }
    if (isKnownCr8iveStartupCrash(bundle))
        metadata.add("cr8ive-arm64-compatibility-v1");
    metadata.sort(false);
    return juce::String::toHexString(metadata.joinIntoString("\n").hashCode64());
}

using ScanFolders = std::vector<juce::File>;
constexpr auto foldersTag = "vst3LatencyScanFolders";

ScanFolders defaultScanFolders()
{
    juce::VST3PluginFormat format;
    const auto paths = format.getDefaultLocationsToSearch();
    ScanFolders folders;
    for (int i = 0; i < paths.getNumPaths(); ++i)
        folders.push_back(paths[i]);
    return folders;
}

bool addScanFolder(ScanFolders& folders, const juce::File& folder)
{
    if (folder == juce::File() || std::find(folders.begin(), folders.end(), folder) != folders.end())
        return false;
    folders.push_back(folder);
    return true;
}

ScanFolders readScanFolders(const juce::File& settingsFile)
{
    auto xml = juce::parseXML(settingsFile);
    if (xml == nullptr || !xml->hasTagName(foldersTag))
        return defaultScanFolders();

    ScanFolders folders;
    for (auto* entry : xml->getChildIterator())
    {
        const auto path = entry->getStringAttribute("path");
        if (entry->hasTagName("folder") && juce::File::isAbsolutePath(path))
            addScanFolder(folders, juce::File(path));
    }
    return folders;
}

juce::Result writeScanFolders(const juce::File& settingsFile, const ScanFolders& folders)
{
    const auto directory = settingsFile.getParentDirectory().createDirectory();
    if (directory.failed())
        return directory;
    juce::XmlElement xml(foldersTag);
    for (const auto& folder : folders)
        xml.createNewChildElement("folder")->setAttribute("path", folder.getFullPathName());

    juce::TemporaryFile temporary(settingsFile);
    if (!xml.writeTo(temporary.getFile()) || !temporary.overwriteTargetFileWithTemporary())
        return juce::Result::fail(utf8("Не удалось записать список папок."));
    return juce::Result::ok();
}

struct ScanPlan
{
    juce::StringArray paths;
    std::map<juce::String, juce::String> signatures;
};

ScanPlan discoverPlugins(const ScanFolders& folders)
{
    juce::VST3PluginFormat format;
    juce::FileSearchPath searchPaths;
    for (const auto& folder : folders)
        searchPaths.add(folder);
    ScanPlan plan;
    plan.paths = format.searchPathsForPlugins(searchPaths, true, false);
    plan.paths.removeDuplicates(false);
    for (const auto& path : plan.paths)
        plan.signatures.emplace(path, bundleSignature(juce::File(path)));
    return plan;
}

juce::String scanProgressDetail(const juce::XmlElement& checkpoint)
{
    const auto phase = checkpoint.getStringAttribute("phase");
    if (phase == "enumerating")
        return utf8("Чтение списка плагинов…");
    if (phase == "done")
        return utf8("Сохранение результатов…");
    if (phase != "measuring")
        return {};

    const int task = checkpoint.getIntAttribute("next", -1);
    const int ratesPerPlugin = static_cast<int>(rates.size());
    if (task < 0)
        return {};
    if (task / ratesPerPlugin >= checkpoint.getNumChildElements())
        return utf8("Сохранение результатов…");

    const auto* plugin = checkpoint.getChildElement(task / ratesPerPlugin);
    const auto name = plugin->getStringAttribute("name").trim();
    if (name.isEmpty())
        return utf8("Замер задержки…");
    return utf8("Плагин: ") + name + utf8(" · ") + rateLabel(static_cast<size_t>(task % ratesPerPlugin));
}

struct ShellPluginProgress
{
    int completed = 0, total = 0;
};

ShellPluginProgress shellPluginProgress(const juce::XmlElement& checkpoint)
{
    const auto phase = checkpoint.getStringAttribute("phase");
    if (phase != "measuring" && phase != "done")
        return {};
    const int total = checkpoint.getNumChildElements();
    const int cursor = checkpoint.getIntAttribute("next", 0);
    return { juce::jlimit(0, total, cursor / static_cast<int>(rates.size())), total };
}

class ScanProgressPanel final : public juce::Component
{
public:
    explicit ScanProgressPanel(std::function<void()> hide)
    {
        title.setFont(juce::Font(juce::FontOptions().withHeight(17.0f).withStyle("Bold")));
        title.setColour(juce::Label::textColourId, juce::Colours::white);
        file.setColour(juce::Label::textColourId, juce::Colours::lightgrey);
        detail.setColour(juce::Label::textColourId, juce::Colours::white);
        bar.setPercentageDisplay(true);
        bar.setColour(juce::ProgressBar::backgroundColourId, juce::Colour(0xff303949));
        bar.setColour(juce::ProgressBar::foregroundColourId, juce::Colour(0xff4c83bc));
        for (auto* component : { static_cast<juce::Component*>(&title),
                                 static_cast<juce::Component*>(&file),
                                 static_cast<juce::Component*>(&detail),
                                 static_cast<juce::Component*>(&bar),
                                 static_cast<juce::Component*>(&hideButton) })
            addAndMakeVisible(component);
        hideButton.setTooltip(utf8("Сканирование продолжится после закрытия окна"));
        hideButton.onClick = std::move(hide);
    }

    void update(bool discovering, int completed, int total, const juce::String& current,
                const juce::String& currentDetail, ShellPluginProgress shell)
    {
        const double shellFraction = shell.total > 0 ? shell.completed / static_cast<double>(shell.total) : 0.0;
        fraction = discovering ? -1.0 : total > 0
            ? juce::jlimit(0.0, 1.0, (completed + shellFraction) / total) : 1.0;
        auto heading = discovering ? utf8("Поиск установленных VST3…")
                                  : utf8("Проверено пакетов: ") + juce::String(completed)
                                        + utf8(" из ") + juce::String(total);
        if (!discovering && shell.total > 0)
            heading += utf8(" · Плагинов: ") + juce::String(shell.completed)
                       + utf8(" из ") + juce::String(shell.total);
        title.setText(heading, juce::dontSendNotification);
        file.setText(current, juce::dontSendNotification);
        file.setTooltip(current);
        detail.setText(currentDetail, juce::dontSendNotification);
        detail.setTooltip(currentDetail);
    }

    void resized() override
    {
        auto area = getLocalBounds().reduced(16);
        title.setBounds(area.removeFromTop(25));
        file.setBounds(area.removeFromTop(23));
        detail.setBounds(area.removeFromTop(24));
        bar.setBounds(area.removeFromTop(23));
        area.removeFromTop(9);
        hideButton.setBounds(area.removeFromTop(28).removeFromRight(110));
    }

    double progress() const { return fraction; }
    juce::String getDetailText() const { return detail.getText(); }
    void pressHideForTest() { hideButton.onClick(); }

    void paint(juce::Graphics& g) override { g.fillAll(juce::Colour(0xff171b22)); }

private:
    juce::Label title, file, detail;
    double fraction = -1.0;
    juce::ProgressBar bar { fraction };
    juce::TextButton hideButton { utf8("Скрыть") };
};

class ScanProgressWindow final : public juce::DocumentWindow
{
public:
    explicit ScanProgressWindow(bool useDesktop)
        : DocumentWindow(utf8("Сканирование VST3"), juce::Colour(0xff171b22),
                         juce::DocumentWindow::closeButton, useDesktop)
    {
        setUsingNativeTitleBar(useDesktop);
        setResizable(false, false);
        panel = new ScanProgressPanel([this] { closeButtonPressed(); });
        setContentOwned(panel, false);
        if (useDesktop)
            centreWithSize(500, 207);
        else
            setSize(500, 207);
    }

    void closeButtonPressed() override { setVisible(false); }
    ScanProgressPanel* panel = nullptr;
};

class ScanFoldersPanel final : public juce::Component, private juce::ListBoxModel
{
public:
    using Apply = std::function<juce::Result(const ScanFolders&)>;

    ScanFoldersPanel(Apply save, std::function<void()> dismiss)
    {
        list.setModel(this);
        list.setRowHeight(29);
        list.setColour(juce::ListBox::backgroundColourId, juce::Colour(0xff202733));
        list.setTitle(utf8("Папки VST3"));
        help.setText(utf8("Сканируются только папки из этого списка, включая вложенные папки."),
                     juce::dontSendNotification);
        help.setColour(juce::Label::textColourId, juce::Colours::lightgrey);
        message.setColour(juce::Label::textColourId, juce::Colour(0xffffb573));
        for (auto* component : { static_cast<juce::Component*>(&list),
                                 static_cast<juce::Component*>(&help),
                                 static_cast<juce::Component*>(&message),
                                 static_cast<juce::Component*>(&add),
                                 static_cast<juce::Component*>(&remove),
                                 static_cast<juce::Component*>(&restore),
                                 static_cast<juce::Component*>(&apply),
                                 static_cast<juce::Component*>(&cancel) })
            addAndMakeVisible(component);
        add.onClick = [this] { chooseFolder(); };
        remove.onClick = [this] { removeSelected(); };
        restore.onClick = [this] { setFolders(defaultScanFolders()); };
        cancel.onClick = dismiss;
        apply.onClick = [this, save = std::move(save), dismiss = std::move(dismiss)]
        {
            const auto outcome = save(folders);
            if (outcome.failed())
                message.setText(utf8("Не удалось сохранить папки: ") + outcome.getErrorMessage(),
                                juce::dontSendNotification);
            else
                dismiss();
        };
    }

    ~ScanFoldersPanel() override
    {
        stopChoosingFolder();
        list.setModel(nullptr);
    }

    void setFolders(const ScanFolders& newFolders)
    {
        folders = newFolders;
        reload();
    }

    void stopChoosingFolder() { chooser.reset(); }

    void resized() override
    {
        auto area = getLocalBounds().reduced(16);
        help.setBounds(area.removeFromTop(34));
        auto buttons = area.removeFromBottom(32);
        apply.setBounds(buttons.removeFromRight(165).reduced(3));
        cancel.setBounds(buttons.removeFromRight(88).reduced(3));
        message.setBounds(area.removeFromBottom(27));
        auto edit = area.removeFromBottom(32);
        add.setBounds(edit.removeFromLeft(135).reduced(3));
        remove.setBounds(edit.removeFromLeft(106).reduced(3));
        restore.setBounds(edit.removeFromLeft(175).reduced(3));
        list.setBounds(area);
    }

    void paint(juce::Graphics& g) override { g.fillAll(juce::Colour(0xff171b22)); }

    static bool checkEditing(const ScanFolders& original, const juce::File& extra)
    {
        ScanFolders applied;
        bool dismissed = false;
        ScanFoldersPanel view([&](const ScanFolders& listToSave)
        {
            applied = listToSave;
            return juce::Result::ok();
        }, [&] { dismissed = true; });
        view.setSize(640, 360);
        view.setFolders(original);
        if (original.empty())
            return false;
        view.list.selectRow(0);
        view.remove.onClick();
        if (view.folders.size() + 1 != original.size()
            || std::find(view.folders.begin(), view.folders.end(), original.front()) != view.folders.end())
            return false;
        view.acceptFolder(extra);
        view.acceptFolder(extra);
        if (view.folders.size() != original.size() || view.folders.back() != extra)
            return false;
        view.apply.onClick();
        if (!dismissed || applied != view.folders)
            return false;
        view.restore.onClick();
        return view.folders == defaultScanFolders();
    }

private:
    int getNumRows() override { return static_cast<int>(folders.size()); }

    void paintListBoxItem(int row, juce::Graphics& g, int width, int height, bool selected) override
    {
        if (row < 0 || row >= getNumRows())
            return;
        if (selected)
            g.fillAll(juce::Colour(0xff284664));
        g.setColour(juce::Colours::white);
        g.drawFittedText(folders[static_cast<size_t>(row)].getFullPathName(),
                         8, 0, juce::jmax(1, width - 16), height, juce::Justification::centredLeft, 1);
    }

    juce::String getTooltipForRow(int row) override
    {
        return row >= 0 && row < getNumRows() ? folders[static_cast<size_t>(row)].getFullPathName() : juce::String{};
    }

    void selectedRowsChanged(int row) override { remove.setEnabled(row >= 0 && row < getNumRows()); }

    void reload(int row = -1)
    {
        list.deselectAllRows();
        list.updateContent();
        if (row >= 0 && row < getNumRows())
            list.selectRow(row);
        remove.setEnabled(list.getSelectedRow() >= 0);
        message.setText(folders.empty() ? utf8("Список пуст: плагины сканироваться не будут.") : juce::String{},
                        juce::dontSendNotification);
        list.repaint();
    }

    void removeSelected()
    {
        const int row = list.getSelectedRow();
        if (row < 0 || row >= getNumRows())
            return;
        folders.erase(folders.begin() + row);
        reload(juce::jmin(row, getNumRows() - 1));
    }

    void acceptFolder(const juce::File& folder)
    {
        if (!folder.isDirectory())
            return;
        if (addScanFolder(folders, folder))
            reload(getNumRows() - 1);
        else
            message.setText(utf8("Эта папка уже есть в списке."), juce::dontSendNotification);
    }

    void chooseFolder()
    {
        if (chooser != nullptr)
            return;
        const int row = list.getSelectedRow();
        const auto start = row >= 0 && row < getNumRows() && folders[static_cast<size_t>(row)].isDirectory()
            ? folders[static_cast<size_t>(row)] : juce::File::getSpecialLocation(juce::File::userHomeDirectory);
        chooser = std::make_unique<juce::FileChooser>(utf8("Выберите папку с плагинами VST3"), start);
        const juce::Component::SafePointer<ScanFoldersPanel> safe(this);
        chooser->launchAsync(juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories,
                             [safe](const juce::FileChooser& dialog)
        {
            if (safe != nullptr)
            {
                const auto folder = dialog.getResult();
                safe->chooser.reset();
                safe->acceptFolder(folder);
            }
        });
    }

    ScanFolders folders;
    juce::ListBox list;
    juce::Label help, message;
    juce::TextButton add { utf8("Добавить папку…") };
    juce::TextButton remove { utf8("Удалить") };
    juce::TextButton restore { utf8("Папки по умолчанию") };
    juce::TextButton apply { utf8("Сохранить и обновить") };
    juce::TextButton cancel { utf8("Отмена") };
    std::unique_ptr<juce::FileChooser> chooser;
};

class ScanFoldersWindow final : public juce::DocumentWindow
{
public:
    explicit ScanFoldersWindow(ScanFoldersPanel::Apply save)
        : DocumentWindow(utf8("Папки VST3"), juce::Colour(0xff171b22), juce::DocumentWindow::closeButton)
    {
        setUsingNativeTitleBar(true);
        setResizable(true, false);
        setResizeLimits(530, 280, 1200, 850);
        panel = new ScanFoldersPanel(std::move(save), [this] { closeButtonPressed(); });
        setContentOwned(panel, false);
        centreWithSize(690, 390);
    }

    void open(const ScanFolders& folders)
    {
        if (!isVisible())
        {
            panel->setFolders(folders);
            setVisible(true);
            applyWindowsAppIcon(*this);
        }
        toFront(true);
    }

    void closeButtonPressed() override
    {
        panel->stopChoosingFolder();
        setVisible(false);
    }

private:
    ScanFoldersPanel* panel = nullptr;
};

class FilterEditor final : public juce::TextEditor
{
public:
    bool keyPressed(const juce::KeyPress& key) override
    {
        return (handleKey && handleKey(key)) || juce::TextEditor::keyPressed(key);
    }
    std::function<bool(const juce::KeyPress&)> handleKey;
};

class FilterHeader final : public juce::TableHeaderComponent,
                           private juce::TableHeaderComponent::Listener
{
public:
    static constexpr int titleHeight = 28, filterHeight = 32;

    FilterHeader()
    {
        setLookAndFeel(&theme);
        addListener(this);
        addAndMakeVisible(filterRow);
        for (auto& field : fields)
            filterRow.addChildComponent(field);
        ratePicker.setTitle(utf8("Частота дискретизации"));
        ratePicker.setTooltip(utf8("Частота для таблицы, сортировки и экспорта"));
        for (size_t i = 0; i < rates.size(); ++i)
            ratePicker.addItem(rateLabel(i), static_cast<int>(i) + 1);
        ratePicker.setSelectedId(1, juce::dontSendNotification);
        filterRow.addChildComponent(ratePicker);
    }

    ~FilterHeader() override
    {
        removeListener(this);
        setLookAndFeel(nullptr);
    }

    void moved() override { if (onLayout) onLayout(); }
    void resized() override
    {
        juce::TableHeaderComponent::resized();
        filterRow.setBounds(0, titleHeight, getWidth(), filterHeight);
        for (size_t i = 0; i < fields.size(); ++i)
        {
            const auto area = filterCell(static_cast<int>(i) + 1);
            fields[i].setVisible(!area.isEmpty());
            fields[i].setBounds(area);
        }

        const auto rateArea = filterCell(latencyColumn);
        ratePicker.setVisible(!rateArea.isEmpty());
        ratePicker.setBounds(rateArea);
        if (onLayout)
            onLayout();
    }

    std::array<FilterEditor, 3> fields;
    juce::ComboBox ratePicker;
    std::function<void()> onLayout;

private:
    juce::Rectangle<int> filterCell(int column) const
    {
        const auto index = getIndexOfColumnId(column, true);
        return index < 0 ? juce::Rectangle<int>{}
                         : getColumnPosition(index).withY(0).withHeight(filterHeight).reduced(3);
    }

    class Theme final : public juce::LookAndFeel_V4
    {
    public:
        void drawTableHeaderBackground(juce::Graphics& g, juce::TableHeaderComponent& header) override
        {
            g.fillAll(header.findColour(juce::TableHeaderComponent::backgroundColourId));
            g.setColour(juce::Colours::black.withAlpha(0.35f));
            g.fillRect(0, titleHeight - 1, header.getWidth(), 1);
            g.fillRect(0, titleHeight + filterHeight - 1, header.getWidth(), 1);
        }

        void drawTableHeaderColumn(juce::Graphics& g, juce::TableHeaderComponent& header,
                                   const juce::String& name, int id, int width, int height,
                                   bool over, bool down, int flags) override
        {
            juce::LookAndFeel_V4::drawTableHeaderColumn(g, header, name, id, width,
                juce::jmin(height, titleHeight), over, down, flags);
        }
    };

    void tableColumnsChanged(juce::TableHeaderComponent*) override { resized(); }
    void tableColumnsResized(juce::TableHeaderComponent*) override { resized(); }
    void tableSortOrderChanged(juce::TableHeaderComponent*) override {}
    void tableColumnDraggingChanged(juce::TableHeaderComponent*, int) override { resized(); }

    Theme theme;
    juce::Component filterRow;
};

class Results final : public juce::Component,
                      private juce::TableListBoxModel,
                      private juce::Timer
{
public:
    explicit Results(bool startScan = true, bool useProgressDesktop = true)
        : showProgressOnDesktop(useProgressDesktop), enableScanLog(startScan)
    {
        setColour(juce::ResizableWindow::backgroundColourId, juce::Colour(0xff171b22));
        table.setModel(this);
        table.setRowHeight(32);
        auto newHeader = std::make_unique<FilterHeader>();
        filterHeader = newHeader.get();
        table.setHeader(std::move(newHeader));
        table.setHeaderHeight(FilterHeader::titleHeight + FilterHeader::filterHeight);
        auto& header = *filterHeader;
        header.addColumn(utf8("Плагин"), 1, 208, 123);
        header.addColumn(utf8("Производитель"), 2, 150, 110);
        header.addColumn(utf8("Категория"), 3, 144, 96);
        header.addColumn(utf8("Задержка, мс"), latencyColumn, 160, 115);
        header.ratePicker.onChange = [this]
        {
            const int rate = filterHeader->ratePicker.getSelectedId() - 1;
            if (rate >= 0 && rate < static_cast<int>(rates.size()) && selectedRateIndex != static_cast<size_t>(rate))
            {
                selectedRateIndex = static_cast<size_t>(rate);
                refresh();
            }
        };
        header.setStretchToFitActive(true);
        header.setSortColumnId(1, true);
        const std::array<juce::String, 3> filterLabels {
            utf8("Плагин"), utf8("Производитель"), utf8("Категория")
        };
        for (size_t i = 0; i < header.fields.size(); ++i)
        {
            auto& field = header.fields[i];
            field.setName(filterLabels[i]);
            field.setTitle(filterLabels[i]);
            field.setTextToShowWhenEmpty(i == 0 ? utf8("Введите название") : utf8("Введите первую букву"),
                                         juce::Colours::lightgrey);
            field.onTextChange = [this, i]
            {
                chosenFilters[i] = false;
                updateVisibleRows();
                if (i != 0 && filterHeader->fields[i].hasKeyboardFocus(true))
                    showSuggestions(static_cast<int>(i));
            };
            field.onFocusLost = [this, i]
            {
                if (suggestionField == static_cast<int>(i))
                    closeSuggestions();
            };
            if (i != 0)
                field.handleKey = [this, i](const juce::KeyPress& key)
                {
                    return suggestionKey(static_cast<int>(i), key);
                };
        }
        addAndMakeVisible(table);
        addChildComponent(suggestionBox);
        suggestionBox.setAlwaysOnTop(true);
        for (size_t i = 0; i < suggestionButtons.size(); ++i)
        {
            auto& button = suggestionButtons[i];
            button.setWantsKeyboardFocus(false);
            button.setMouseClickGrabsKeyboardFocus(false);
            button.setClickingTogglesState(false);
            button.onClick = [this, i] { chooseSuggestion(static_cast<int>(i)); };
            suggestionBox.addChildComponent(button);
        }
        header.onLayout = [this] { positionSuggestions(); };
        addAndMakeVisible(resetButton);
        resetButton.setEnabled(false);
        resetButton.onClick = [this] { resetFilters(); };
        status.setJustificationType(juce::Justification::centredLeft);
        details.setText(utf8("«—» означает, что для выбранной частоты задержку получить не удалось."),
                        juce::dontSendNotification);
        status.setColour(juce::Label::textColourId, juce::Colours::white);
        details.setColour(juce::Label::textColourId, juce::Colours::white);
        addAndMakeVisible(foldersButton);
        foldersButton.onClick = [this] { openScanFolders(); };
        addAndMakeVisible(refreshButton);
        refreshButton.onClick = [this] { beginScan(); };
        addChildComponent(progressButton);
        progressButton.onClick = [this] { openScanProgress(); };
        addAndMakeVisible(status);
        addAndMakeVisible(details);
        addAndMakeVisible(saveExcel);
        saveExcel.setEnabled(false);
        saveExcel.onClick = [this] { exportResults(); };
        if (startScan)
        {
            scanFolders = readScanFolders(folderSettingsFile);
            beginScan();
        }
    }

    static bool checkFilterLayout()
    {
        Results view(false, false);
        view.setSize(860, 560);
        auto& header = *view.filterHeader;
        const auto aligned = [&]
        {
            for (int id = 1; id <= 3; ++id)
            {
                auto& field = header.fields[static_cast<size_t>(id - 1)];
                const auto index = header.getIndexOfColumnId(id, true);
                if (index < 0 || !field.isVisible())
                    return false;
                const auto position = view.table.getLocalArea(&field, field.getLocalBounds());
                const auto column = header.getColumnPosition(index);
                if (position.getX() != header.getX() + column.getX() + 3
                    || position.getWidth() != column.getWidth() - 6
                    || position.getY() != header.getY() + FilterHeader::titleHeight + 3)
                    return false;
            }
            const int index = header.getIndexOfColumnId(latencyColumn, true);
            if (index < 0 || !header.ratePicker.isVisible())
                return false;
            const auto column = header.getColumnPosition(index);
            return header.getNumColumns(true) == 4 && header.getColumnName(latencyColumn) == utf8("Задержка, мс")
                && header.ratePicker.getX() == column.getX() + 3
                && header.ratePicker.getWidth() == column.getWidth() - 6
                && header.ratePicker.getY() == header.fields[0].getY()
                && view.table.getHeaderHeight() == FilterHeader::titleHeight + FilterHeader::filterHeight;
        };
        if (!aligned() || !view.foldersButton.isVisible()
            || view.foldersButton.getRight() >= view.refreshButton.getX()
            || view.foldersButton.getY() != view.refreshButton.getY()
            || !view.resetButton.isVisible() || view.resetButton.isEnabled()
            || view.resetButton.getRight() >= view.saveExcel.getX()
            || view.resetButton.getY() != view.saveExcel.getY()
            || view.saveExcel.getButtonText() != utf8("Экспорт в Excel")
            || header.ratePicker.getNumItems() != 2 || header.ratePicker.getSelectedId() != 1
            || header.ratePicker.getItemText(0) != utf8("44,1 кГц")
            || header.ratePicker.getItemText(1) != utf8("88,2 кГц"))
            return false;
        header.moveColumn(3, 0);
        header.setColumnWidth(2, 185);
        view.setSize(930, 560);
        header.resized();
        if (!aligned())
            return false;

        view.rows = { { "Tube", "Example", "Delay", {}, {} },
                      { "Tape", "Example Audio", "Delay|Stereo", {}, {} } };
        header.fields[1].setText("e", false);
        view.updateVisibleRows();
        view.showSuggestions(1);
        if (!view.suggestionBox.isVisible() || view.suggestions.size() != 2
            || !view.suggestionKey(1, juce::KeyPress(juce::KeyPress::downKey))
            || !view.suggestionKey(1, juce::KeyPress(juce::KeyPress::returnKey))
            || header.fields[1].getText() != "Example" || view.visibleRows.size() != 1
            || view.suggestionBox.isVisible())
            return false;
        header.fields[2].setText("d", false);
        view.showSuggestions(2);
        if (!view.suggestionBox.isVisible()
            || !view.suggestionKey(2, juce::KeyPress(juce::KeyPress::escapeKey))
            || view.suggestionBox.isVisible())
            return false;

        view.sortOrderChanged(2, false);
        header.fields[0].setText("tube", false);
        view.updateVisibleRows();
        view.showSuggestions(2);
        if (view.visibleRows.size() != 1 || !view.resetButton.isEnabled() || !view.suggestionBox.isVisible())
            return false;
        view.resetButton.onClick();
        if (!std::all_of(header.fields.begin(), header.fields.end(),
                         [](const auto& field) { return field.getText().isEmpty(); })
            || view.chosenFilters[1] || view.suggestionBox.isVisible() || view.resetButton.isEnabled()
            || view.visibleRows.size() != 2 || view.sortColumn != 2 || view.sortAscending
            || view.visibleRows.front().vendor != "Example Audio")
            return false;

        view.rows.clear();
        juce::XmlElement exampleScan("scan");
        const auto addExample = [&](const char* name, const std::array<int, rates.size()>& samples)
        {
            auto* plugin = exampleScan.createNewChildElement("plugin");
            plugin->setAttribute("name", name);
            plugin->setAttribute("category", "Fx|Delay");
            for (size_t i = 0; i < rates.size(); ++i)
                if (samples[i] >= 0)
                    plugin->setAttribute("hz" + juce::String(rates[i]), samples[i]);
        };
        addExample("Tape A", { 441, 882 });
        addExample("Tape B", { 882, 441 });
        addExample("Tape C", { -1, -1 });
        addExample("Reverb", { 0, 0 });
        view.appendRows(exampleScan, {});
        if (view.rows.front().samples != std::array<int, rates.size()> { 441, 882 }
            || latencyText(view.rows.front().samples[1], 1) != "10.00"
            || latencyText(175, 1) != "1.98" || latencyText(176, 1) != "2.00"
            || !latencyText(-1, 1).isEmpty())
            return false;

        header.fields[0].setText("Tape", false);
        view.sortOrderChanged(latencyColumn, true);
        const auto pick = [&](int id)
        {
            header.ratePicker.setSelectedId(id, juce::dontSendNotification);
            header.ratePicker.onChange();
            return view.selectedRateIndex == static_cast<size_t>(id - 1)
                && view.visibleRows.size() == 3 && view.visibleRows.back().name == "Tape C";
        };
        if (!(pick(1) && view.visibleRows.front().name == "Tape A"
              && pick(2) && view.visibleRows.front().name == "Tape B"))
            return false;
        view.sortOrderChanged(latencyColumn, false);
        if (view.visibleRows.front().name != "Tape A" || header.fields[0].getText() != "Tape")
            return false;
        view.rows = { { "Tape Y", "Example", "Delay", {}, { 0, 110 } },
                      { "Tape Z", "Example", "Delay", {}, { 0, 111 } } };
        view.refresh();
        if (latencyText(110, 1) != "1.25" || latencyText(111, 1) != "1.26"
            || latencyText(109, 1) != "1.24" || view.visibleRows.front().name != "Tape Z")
            return false;
        view.rows[0].samples[1] = 107;
        view.rows[1].samples[1] = 107;
        view.sortOrderChanged(latencyColumn, true);
        return latencyText(107, 1) == "1.21" && view.visibleRows.front().name == "Tape Z";
    }

    static bool checkScanProgress()
    {
        Results view(false, false);
        view.setSize(870, 560);
        view.setScanRunning(true);
        view.scanPending = true;
        view.progressButton.onClick();
        if (view.scanProgress == nullptr || !view.scanProgress->isVisible()
            || view.scanProgress->panel->progress() >= 0.0 || view.refreshButton.isEnabled())
            return false;

        view.scanPending = false;
        const auto temporary = juce::File::getSpecialLocation(juce::File::tempDirectory);
        view.paths.add(temporary.getNonexistentChildFile("latency-test-missing-a", ".vst3").getFullPathName());
        view.paths.add(temporary.getNonexistentChildFile("latency-test-missing-b", ".vst3").getFullPathName());
        view.startTimer(50);
        view.timerCallback();
        if (view.worker == nullptr || view.scanProgress->panel->progress() != 0.0)
            return false;

        auto* const firstWorker = view.worker.get();
        view.scanProgress->panel->pressHideForTest();
        if (view.scanProgress->isVisible() || view.worker.get() != firstWorker || !view.isTimerRunning())
            return false;
        view.progressButton.onClick();
        if (!view.scanProgress->isVisible())
            return false;
        view.scanProgress->closeButtonPressed();
        if (view.scanProgress->isVisible() || view.worker.get() != firstWorker || !view.isTimerRunning())
            return false;

        bool sawHalf = false;
        juce::XmlElement shell("scan");
        shell.setAttribute("phase", "enumerating");
        if (scanProgressDetail(shell) != utf8("Чтение списка плагинов…"))
            return false;
        shell.setAttribute("phase", "measuring");
        shell.createNewChildElement("plugin")->setAttribute("name", "Effect A");
        shell.createNewChildElement("plugin")->setAttribute("name", "Effect B");
        shell.setAttribute("next", 1);
        if (scanProgressDetail(shell) != utf8("Плагин: Effect A · 88,2 кГц"))
            return false;
        shell.setAttribute("next", 3);
        view.workerDetail = scanProgressDetail(shell);
        view.refreshProgressWindow();
        if (view.scanProgress->panel->getDetailText() != utf8("Плагин: Effect B · 88,2 кГц"))
            return false;
        view.workerShellProgress = shellPluginProgress(shell);
        view.refreshProgressWindow();
        if (view.workerShellProgress.completed != 1 || view.workerShellProgress.total != 2
            || view.scanProgress->panel->progress() != 0.25)
            return false;
        view.workerShellProgress = {};
        shell.setAttribute("next", 4);
        if (scanProgressDetail(shell) != utf8("Сохранение результатов…"))
            return false;

        const auto limit = juce::Time::getMillisecondCounterHiRes() + 15000.0;
        while (view.isTimerRunning() && juce::Time::getMillisecondCounterHiRes() < limit)
        {
            juce::Thread::sleep(10);
            view.timerCallback();
            sawHalf = sawHalf || view.scanProgress->panel->progress() == 0.5;
            if (view.scanProgress->isVisible())
                return false;
        }
        return sawHalf && !view.isTimerRunning() && view.refreshButton.isEnabled()
            && !view.progressButton.isVisible() && view.rows.size() == 2
            && view.scanProgress->panel->progress() == 1.0;
    }

    ~Results() override
    {
        stopTimer();
        scanProgress.reset();
        foldersWindow.reset();
        filterHeader->onLayout = nullptr;
        filterHeader->ratePicker.onChange = nullptr;
        resetButton.onClick = nullptr;
        for (auto& field : filterHeader->fields)
        {
            field.onTextChange = nullptr;
            field.onFocusLost = nullptr;
            field.handleKey = nullptr;
        }
        if (worker != nullptr)
        {
            if (worker->isRunning())
                worker->kill();
        }
        if (!durableWaveCheckpoint)
            result.deleteFile();
        table.setModel(nullptr);
    }

    void resized() override
    {
        auto area = getLocalBounds().reduced(16);
        auto toolbar = area.removeFromTop(32);
        foldersButton.setBounds(toolbar.removeFromLeft(115).reduced(3));
        refreshButton.setBounds(toolbar.removeFromLeft(102).reduced(3));
        if (progressButton.isVisible())
            progressButton.setBounds(toolbar.removeFromLeft(145).reduced(3));
        saveExcel.setBounds(toolbar.removeFromRight(142).reduced(3));
        resetButton.setBounds(toolbar.removeFromRight(150).reduced(3));
        status.setBounds(toolbar);
        details.setBounds(area.removeFromBottom(30));
        table.setBounds(area);
        positionSuggestions();
    }

    void paint(juce::Graphics& graphics) override
    {
        graphics.fillAll(findColour(juce::ResizableWindow::backgroundColourId));
    }

private:
    static constexpr int suggestionHeight = 26;

    void resetFilters()
    {
        closeSuggestions();
        for (auto& field : filterHeader->fields)
            field.setText({}, false);
        chosenFilters.fill(false);
        updateVisibleRows();
    }

    void closeSuggestions()
    {
        suggestionField = -1;
        activeSuggestion = -1;
        suggestions.clear();
        suggestionBox.setVisible(false);
    }

    void positionSuggestions()
    {
        if (suggestionField < 0 || suggestions.isEmpty())
            return;
        auto& field = filterHeader->fields[static_cast<size_t>(suggestionField)];
        if (!field.isVisible())
        {
            closeSuggestions();
            return;
        }
        auto anchor = getLocalArea(&field, field.getLocalBounds()).getIntersection(table.getBounds());
        const int room = getHeight() - anchor.getBottom() - 5;
        if (anchor.isEmpty() || room < suggestionHeight)
        {
            suggestionBox.setVisible(false);
            return;
        }
        const int limit = juce::jmin(suggestions.size(), room / suggestionHeight);
        const int width = juce::jmin(juce::jmax(anchor.getWidth(), 190), getWidth() - anchor.getX() - 4);
        suggestionBox.setBounds(anchor.getX(), anchor.getBottom(), width, limit * suggestionHeight);
        for (int i = 0; i < maxSuggestions; ++i)
        {
            auto& button = suggestionButtons[static_cast<size_t>(i)];
            button.setVisible(i < limit);
            if (i < limit)
                button.setBounds(0, i * suggestionHeight, width, suggestionHeight);
        }
        if (activeSuggestion >= limit)
            activeSuggestion = limit - 1;
        updateSuggestionSelection();
        suggestionBox.setVisible(true);
    }

    void updateSuggestionSelection()
    {
        for (int i = 0; i < maxSuggestions; ++i)
            suggestionButtons[static_cast<size_t>(i)].setToggleState(i == activeSuggestion,
                                                                    juce::dontSendNotification);
    }

    void showSuggestions(int column)
    {
        const auto nextSuggestions = completeFilter(rows, column,
            filterHeader->fields[static_cast<size_t>(column)].getText().trim());
        if (nextSuggestions.isEmpty())
        {
            closeSuggestions();
            return;
        }
        if (suggestionField != column || suggestions != nextSuggestions)
            activeSuggestion = -1;
        suggestionField = column;
        suggestions = nextSuggestions;
        for (int i = 0; i < suggestions.size(); ++i)
            suggestionButtons[static_cast<size_t>(i)].setButtonText(suggestions[i]);
        positionSuggestions();
    }

    void chooseSuggestion(int index)
    {
        if (!suggestionBox.isVisible() || suggestionField < 0 || index < 0
            || index >= suggestionBox.getHeight() / suggestionHeight)
            return;
        const auto column = static_cast<size_t>(suggestionField);
        const auto value = suggestions[index];
        closeSuggestions();
        auto& field = filterHeader->fields[column];
        field.setText(value, false);
        field.moveCaretToEnd();
        chosenFilters[column] = true;
        updateVisibleRows();
    }

    bool suggestionKey(int column, const juce::KeyPress& key)
    {
        if (column != suggestionField || !suggestionBox.isVisible())
            return false;
        const int code = key.getKeyCode();
        const int limit = suggestionBox.getHeight() / suggestionHeight;
        if (code == juce::KeyPress::escapeKey)
            closeSuggestions();
        else if (code == juce::KeyPress::downKey || code == juce::KeyPress::upKey)
        {
            const int direction = code == juce::KeyPress::downKey ? 1 : -1;
            activeSuggestion = activeSuggestion < 0 ? (direction > 0 ? 0 : limit - 1)
                                                   : (activeSuggestion + direction + limit) % limit;
            updateSuggestionSelection();
        }
        else if (code == juce::KeyPress::returnKey || code == juce::KeyPress::tabKey)
            chooseSuggestion(juce::jmax(0, activeSuggestion));
        else
            return false;
        return true;
    }

    int getNumRows() override { return static_cast<int>(visibleRows.size()); }

    void paintRowBackground(juce::Graphics& graphics, int row, int, int, bool selected) override
    {
        graphics.fillAll(juce::Colour(selected ? 0xff284664
                                               : row % 2 == 0 ? 0xff1e2530 : 0xff242d39));
    }

    void paintCell(juce::Graphics& graphics, int row, int column,
                   int width, int height, bool) override
    {
        if (!juce::isPositiveAndBelow(row, getNumRows()))
            return;

        const auto& item = visibleRows[static_cast<size_t>(row)];
        juce::String value;
        if (column >= 1 && column <= 3)
            value = column == 1 ? item.name : column == 2 ? item.vendor : item.category;
        else if (column == latencyColumn)
        {
            const auto samples = item.samples[selectedRateIndex];
            value = samples < 0 ? utf8("—")
                : latencyText(samples, selectedRateIndex).replaceCharacter('.', ',');
        }
        graphics.setColour(juce::Colours::white);
        graphics.drawText(value, 8, 0, width - 16, height,
                          column <= 3 ? juce::Justification::centredLeft
                                      : juce::Justification::centredRight, true);
    }

    juce::String getCellTooltip(int row, int) override
    {
        if (!juce::isPositiveAndBelow(row, getNumRows()))
            return {};
        const auto& item = visibleRows[static_cast<size_t>(row)];
        return item.diagnostic.isEmpty() ? item.path
                                         : item.path + "\n" + item.diagnostic.trimEnd();
    }

    void sortOrderChanged(int column, bool ascending) override
    {
        if (column < 1 || column > latencyColumn)
            return;
        if (sortColumn == column && sortAscending == ascending)
            return;
        sortColumn = column;
        sortAscending = ascending;
        refresh();
    }

    void exportResults()
    {
        if (chooser != nullptr)
            return;

        const auto suggested = juce::File::getSpecialLocation(juce::File::userDocumentsDirectory)
                                   .getChildFile("VST3 Latency.xlsx");
        chooser = std::make_unique<juce::FileChooser>(utf8("Экспорт в Excel"), suggested, "*.xlsx");
        chooser->launchAsync(juce::FileBrowserComponent::saveMode
                                 | juce::FileBrowserComponent::canSelectFiles
                                 | juce::FileBrowserComponent::warnAboutOverwriting,
                             [this, resultRows = visibleRows, rate = selectedRateIndex](const juce::FileChooser& dialog)
        {
            const auto destination = dialog.getResult();
            if (destination != juce::File() && !saveResults(destination, resultRows, rate))
                juce::AlertWindow::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon,
                    utf8("Ошибка экспорта"), utf8("Не удалось сохранить результаты."), {}, this);
            chooser.reset();
        });
    }

    void refresh()
    {
        std::stable_sort(rows.begin(), rows.end(), [this](const Row& left, const Row& right)
        {
            int order = 0;
            if (sortColumn == 1)
                order = left.name.compareNatural(right.name);
            else if (sortColumn == 2)
                order = left.vendor.compareNatural(right.vendor);
            else if (sortColumn == 3)
                order = left.category.compareNatural(right.category);
            else if (sortColumn == latencyColumn)
            {
                const auto a = latencyHundredths(left.samples[selectedRateIndex], selectedRateIndex);
                const auto b = latencyHundredths(right.samples[selectedRateIndex], selectedRateIndex);
                if ((a < 0) != (b < 0))
                    return b < 0;
                order = (a > b) - (a < b);
            }
            return sortAscending ? order < 0 : order > 0;
        });
        updateVisibleRows();
        if (suggestionField >= 0)
            showSuggestions(suggestionField);
    }

    void updateVisibleRows()
    {
        const auto& fields = filterHeader->fields;
        const std::array<juce::String, 3> queries {
            fields[0].getText().trim(), fields[1].getText().trim(), fields[2].getText().trim()
        };
        resetButton.setEnabled(std::any_of(fields.begin(), fields.end(),
            [](const auto& field) { return field.getText().isNotEmpty(); }));
        visibleRows.clear();
        std::copy_if(rows.begin(), rows.end(), std::back_inserter(visibleRows), [&](const Row& row)
        {
            return matchesFilters(row, queries, chosenFilters);
        });
        if (refreshButton.isEnabled())
            updateScanSummary();
        table.updateContent();
        table.repaint();
    }

    void updateScanSummary()
    {
        auto summary = signatures.empty()
                           ? utf8("В выбранных папках плагины VST3 не найдены.")
                           : rowCountText(getNumRows(), static_cast<int>(rows.size()));
        if (cacheWriteFailed)
            summary += utf8(" · кэш не сохранён");
        status.setText(summary, juce::dontSendNotification);
        saveExcel.setEnabled(!visibleRows.empty());
    }

    void appendRows(const juce::XmlElement& scan, const juce::String& path)
    {
        for (auto* plugin : scan.getChildIterator())
        {
            Row row;
            row.name = plugin->getStringAttribute("name");
            row.vendor = plugin->getStringAttribute("vendor");
            row.category = cleanCategory(plugin->getStringAttribute("category"));
            row.path = path;
            row.diagnostic = plugin->getStringAttribute("diagnostic");
            for (size_t i = 0; i < rates.size(); ++i)
                row.samples[i] = plugin->getIntAttribute("hz" + juce::String(rates[i]), -1);
            rows.push_back(std::move(row));
        }
    }

    void writeCache()
    {
        if (auto directory = cacheFile.getParentDirectory().createDirectory(); directory.failed())
        {
            cacheWriteFailed = true;
            return;
        }
        juce::TemporaryFile temporary(cacheFile);
        cacheWriteFailed = !cache.writeTo(temporary.getFile())
                           || !temporary.overwriteTargetFileWithTemporary();
    }

    void loadCache()
    {
        auto saved = cache.getNumChildElements() > 0
                         ? std::make_unique<juce::XmlElement>(cache)
                         : juce::parseXML(cacheFile);
        cache.deleteAllChildElements();
        if (saved == nullptr || !saved->hasTagName(cacheTag))
            return;

        for (auto* entry : saved->getChildIterator())
        {
            const auto path = entry->getStringAttribute("path");
            const auto signature = signatures.find(path);
            if (signature != signatures.end() && entry->getNumChildElements() > 0
                && entry->getStringAttribute("signature") == signature->second)
            {
                appendRows(*entry, path);
                cache.addChildElement(new juce::XmlElement(*entry));
                paths.removeString(path);
            }
        }
        writeCache();
    }

    void logScanIssue(const juce::String& path, const juce::String& issue)
    {
        if (scanLogFile.getParentDirectory().createDirectory().failed())
            return;
        if (scanLogFile.getSize() > 512 * 1024)
            scanLogFile.replaceWithText({});
        scanLogFile.appendText(juce::Time::getCurrentTime().toISO8601(true)
                               + " | " + path + " | " + issue.replaceCharacters("\r\n", "  ") + "\n");
    }

    void recordFailure(const juce::String& path, const juce::String& symptom)
    {
        Row row;
        row.path = path;
        row.name = juce::File(path).getFileNameWithoutExtension();
        row.vendor = symptom;
        row.diagnostic = symptom;
        row.samples.fill(-1);
        rows.push_back(std::move(row));
        if (enableScanLog)
            logScanIssue(path, symptom);
    }

    bool isWaveShell() const
    {
        return next > 0 && next <= paths.size() && wavesInventory::isShell(juce::File(paths[next - 1]));
    }

    bool launchWorker(const juce::String& path, bool skipActive = false)
    {
        worker = std::make_unique<juce::ChildProcess>();
        const auto found = signatures.find(path);
        const auto signature = found != signatures.end() ? found->second : juce::String("-");
        const juce::StringArray command {
            juce::File::getSpecialLocation(juce::File::currentExecutableFile).getFullPathName(),
            workerFlag, path, result.getFullPathName(), signature, skipActive ? "skip-active" : "resume"
        };
        if (!worker->start(command, 0))
        {
            worker.reset();
            return false;
        }
        checkpointTime = result.getLastModificationTime();
        workerDetail = utf8("Чтение списка плагинов…");
        workerShellProgress = {};
        if (isWaveShell())
            if (const auto xml = juce::parseXML(result); xml != nullptr
                && xml->getStringAttribute("sourceSignature") == signature
                && xml->getStringAttribute("ratePlan") == ratePlan
                && xml->getStringAttribute("sourcePath") == path)
            {
                workerDetail = scanProgressDetail(*xml);
                workerShellProgress = shellPluginProgress(*xml);
            }
        deadline = juce::Time::getMillisecondCounterHiRes() + (isWaveShell() ? 180000.0 : 60000.0);
        return true;
    }

    void updateWorkerDeadline()
    {
        const auto latest = result.getLastModificationTime();
        if (latest == checkpointTime)
            return;
        checkpointTime = latest;
        const auto xml = juce::parseXML(result);
        const bool enumerating = xml != nullptr && xml->getStringAttribute("phase") == "enumerating";
        deadline = juce::Time::getMillisecondCounterHiRes() + (enumerating && isWaveShell() ? 180000.0 : 60000.0);
        if (xml != nullptr)
        {
            const auto nextDetail = scanProgressDetail(*xml);
            const auto counts = isWaveShell() ? shellPluginProgress(*xml) : ShellPluginProgress{};
            if (workerDetail != nextDetail || counts.completed != workerShellProgress.completed
                || counts.total != workerShellProgress.total)
            {
                workerDetail = nextDetail;
                workerShellProgress = counts;
                refreshProgressWindow();
            }
        }
    }

    bool collectWorker(bool timedOut, bool exited)
    {
        auto xml = juce::parseXML(result);
        const auto path = paths[next - 1];
        const auto phase = xml != nullptr ? xml->getStringAttribute("phase") : juce::String{};
        const auto exitCode = worker->getExitCode();
        worker.reset();
        const bool done = !timedOut && exitCode == 0 && phase == "done";
        const bool stalled = timedOut || exitCode != 0;

        if (enableScanLog && xml != nullptr && !stalled && xml->getIntAttribute("wavesSkipped") > 0)
        {
            auto note = utf8("Без совпадения с установленными .bundle: ")
                + juce::String(xml->getIntAttribute("wavesSkipped")) + utf8("; включено: ")
                + juce::String(xml->getNumChildElements());
            const auto directory = xml->getStringAttribute("wavesFolder");
            const auto examples = xml->getStringAttribute("wavesExamples");
            if (directory.isNotEmpty())
                note += utf8(" · папка ") + directory;
            if (examples.isNotEmpty())
                note += utf8(" · примеры пропущенных: ") + examples;
            logScanIssue(path, note);
        }

        if (!stalled && (phase == "ara-only" || phase == "compatibility-skip"))
        {
            if (enableScanLog && phase == "compatibility-skip")
                if (const auto* row = xml->getFirstChildElement())
                    logScanIssue(path, row->getStringAttribute("diagnostic"));
            appendRows(*xml, path);
            result.deleteFile();
            refresh();
            return false;
        }

        if (stalled && exited && xml != nullptr && hasActiveMeasurement(*xml) && recoveryAttempts < 6)
        {
            const int task = xml->getIntAttribute("next");
            const auto* row = xml->getChildElement(task / static_cast<int>(rates.size()));
            const auto rate = static_cast<size_t>(task) % rates.size();
            if (enableScanLog)
                logScanIssue(path, (timedOut ? utf8("Тайм-аут замера: ") : utf8("Сбой замера: "))
                    + row->getStringAttribute("name") + ", " + rateLabel(rate));
            ++recoveryAttempts;
            if (launchWorker(path, true))
                return true;
        }

        if (xml != nullptr && xml->hasTagName("scan") && xml->getNumChildElements() > 0)
        {
            const auto interruption = timedOut ? utf8("Часть замеров не завершилась: тайм-аут.")
                                               : utf8("Часть замеров не завершилась: сбой процесса.");
            if (!done)
                for (auto* row : xml->getChildIterator())
                    row->setAttribute("diagnostic", row->getStringAttribute("diagnostic") + interruption);
            appendRows(*xml, path);

            const auto signaturesIt = signatures.find(path);
            bool measured = false;
            for (auto* row : xml->getChildIterator())
            {
                for (const auto rate : rates)
                    measured = measured || row->hasAttribute("hz" + juce::String(rate));
                const auto diagnostic = row->getStringAttribute("diagnostic").trim();
                if (enableScanLog && diagnostic.isNotEmpty())
                    logScanIssue(path, row->getStringAttribute("name") + ": " + diagnostic);
            }
            if (done && measured && xml->getIntAttribute("interrupted") == 0 && signaturesIt != signatures.end()
                && bundleSignature(juce::File(path)) == signaturesIt->second)
            {
                for (auto* row : xml->getChildIterator())
                    row->deleteAllChildElements();
                xml->setAttribute("path", path);
                xml->setAttribute("signature", signaturesIt->second);
                cache.addChildElement(xml.release());
                writeCache();
            }
        }
        else
        {
            auto reason = utf8("Сбой загрузки VST3 (код ") + juce::String(static_cast<juce::int64>(exitCode)) + ")";
            if (timedOut)
                reason = utf8("Тайм-аут перечисления VST3");
            else if (phase == "waves-filtered" && exitCode == 0)
                reason = xml->getStringAttribute("wavesMessage");
            else if (phase == "empty" && exitCode == 0)
                reason = isWaveShell() ? utf8("WaveShell не вернул плагины") : utf8("Пакет не вернул плагины VST3");
            else if (phase == "enumerating")
                reason = utf8("Сбой перечисления VST3 (код ") + juce::String(static_cast<juce::int64>(exitCode)) + ")";
            if (xml != nullptr)
            {
                const auto stage = xml->getStringAttribute("enumerationStage");
                const int index = xml->getIntAttribute("enumerationIndex", -1);
                if (stage.isNotEmpty())
                {
                    reason += utf8(" · этап ") + stage;
                    if (index >= 0)
                        reason += " #" + juce::String(index + 1);
                }
            }
            recordFailure(path, reason);
        }

        const bool keepPartial = durableWaveCheckpoint && !done && phase == "measuring"
            && xml != nullptr && shellPluginProgress(*xml).completed > 0;
        if (!keepPartial)
            result.deleteFile();
        refresh();
        return false;
    }

    void openScanFolders()
    {
        if (foldersWindow == nullptr)
            foldersWindow = std::make_unique<ScanFoldersWindow>([this](const ScanFolders& selected)
            {
                if (selected == scanFolders)
                    return juce::Result::ok();
                const auto outcome = writeScanFolders(folderSettingsFile, selected);
                if (outcome.failed())
                    return outcome;
                scanFolders = selected;
                if (refreshButton.isEnabled())
                    beginScan();
                else
                    rescanAfterCurrent = true;
                return juce::Result::ok();
            });
        foldersWindow->open(scanFolders);
    }

    void setScanRunning(bool running)
    {
        refreshButton.setEnabled(!running);
        progressButton.setVisible(running);
        if (running)
            saveExcel.setEnabled(false);
        resized();
    }

    void refreshProgressWindow()
    {
        if (scanProgress == nullptr)
            return;
        const int completed = next - (worker != nullptr ? 1 : 0);
        const auto current = worker != nullptr && next > 0
            ? juce::File(paths[next - 1]).getFileName() : juce::String{};
        scanProgress->panel->update(scanPending, completed, paths.size(), current,
                                    worker != nullptr ? workerDetail : juce::String{},
                                    worker != nullptr ? workerShellProgress : ShellPluginProgress{});
    }

    void openScanProgress()
    {
        if (refreshButton.isEnabled())
            return;
        autoShowProgress = false;
        if (scanProgress == nullptr)
            scanProgress = std::make_unique<ScanProgressWindow>(showProgressOnDesktop);
        refreshProgressWindow();
        scanProgress->setVisible(true);
        if (showProgressOnDesktop)
        {
            applyWindowsAppIcon(*scanProgress);
            scanProgress->toFront(true);
        }
    }

    void finishScan()
    {
        refreshProgressWindow();
        if (scanProgress != nullptr)
            scanProgress->setVisible(false);
        autoShowProgress = false;
        setScanRunning(false);
        stopTimer();
        if (std::exchange(rescanAfterCurrent, false))
            beginScan();
    }

    void beginScan()
    {
        if (!refreshButton.isEnabled())
            return;
        setScanRunning(true);
        status.setText(utf8("Проверка установленных VST3…"), juce::dontSendNotification);
        scanPending = true;
        autoShowProgress = true;
        autoShowAt = juce::Time::getMillisecondCounterHiRes() + 300.0;
        // Each scan uses a snapshot; edits while scanning apply to the next run.
        discovery = std::async(std::launch::async, discoverPlugins, scanFolders);
        startTimer(50);
    }

    void timerCallback() override
    {
        if (scanPending)
        {
            if (discovery.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready)
            {
                if (autoShowProgress && juce::Time::getMillisecondCounterHiRes() >= autoShowAt)
                    openScanProgress();
                return;
            }

            try
            {
                auto plan = discovery.get();
                paths = std::move(plan.paths);
                signatures = std::move(plan.signatures);
            }
            catch (...)
            {
                scanPending = false;
                paths.clear();
                next = 0;
                status.setText(utf8("Не удалось проверить папки VST3."), juce::dontSendNotification);
                finishScan();
                if (refreshButton.isEnabled())
                    saveExcel.setEnabled(!visibleRows.empty());
                return;
            }
            next = 0;
            rows.clear();
            loadCache();
            refresh();
            scanPending = false;
            if (!paths.isEmpty() && autoShowProgress)
                openScanProgress();
        }
        if (worker != nullptr)
        {
            bool timedOut = false;
            bool exited = !worker->isRunning();
            if (!exited)
            {
                updateWorkerDeadline();
                if (juce::Time::getMillisecondCounterHiRes() < deadline)
                    return;
                timedOut = true;
                worker->kill();
                exited = worker->waitForProcessToFinish(200);
            }
            if (collectWorker(timedOut, exited))
                return;
        }
        if (next >= paths.size())
        {
            updateScanSummary();
            finishScan();
            return;
        }

        const auto path = paths[next++];
        status.setText(utf8("Сканирование ") + juce::String(next) + utf8(" из ")
                           + juce::String(paths.size()) + utf8(" · ") + juce::File(path).getFileName(),
                       juce::dontSendNotification);
        durableWaveCheckpoint = false;
        if (isWaveShell())
        {
            const auto directory = cacheFile.getSiblingFile("waves-progress");
            if (directory.createDirectory().wasOk())
            {
                auto key = path;
               #if JUCE_WINDOWS
                key = key.toLowerCase();
               #endif
                result = directory.getChildFile(juce::String::toHexString(key.hashCode64()) + ".xml");
                durableWaveCheckpoint = true;
            }
            else
            {
                result = juce::File::createTempFile(".xml");
                if (enableScanLog)
                    logScanIssue(path, utf8("Не удалось создать папку для сохранения хода WaveShell."));
            }
        }
        else
            result = juce::File::createTempFile(".xml");
        recoveryAttempts = 0;
        if (!launchWorker(path))
        {
            if (!durableWaveCheckpoint)
                result.deleteFile();
            recordFailure(path, utf8("Не удалось запустить процесс сканирования"));
            refresh();
        }
        refreshProgressWindow();
    }

    juce::TableListBox table;
    juce::Label status, details;
    juce::TextButton foldersButton { utf8("Папки VST3") };
    juce::TextButton refreshButton { utf8("Обновить") };
    juce::TextButton progressButton { utf8("Ход сканирования") };
    juce::TextButton resetButton { utf8("Сбросить фильтры") };
    juce::TextButton saveExcel { utf8("Экспорт в Excel") };
    size_t selectedRateIndex = 0;
    FilterHeader* filterHeader = nullptr;
    juce::Component suggestionBox;
    std::array<juce::TextButton, maxSuggestions> suggestionButtons;
    std::array<bool, 3> chosenFilters {};
    juce::StringArray suggestions;
    int suggestionField = -1, activeSuggestion = -1;
    std::vector<Row> rows, visibleRows;
    juce::StringArray paths;
    std::map<juce::String, juce::String> signatures;
    juce::XmlElement cache { cacheTag };
    const juce::File cacheFile = pluginCacheFile();
    const juce::File folderSettingsFile = cacheFile.getSiblingFile("scan-folders.xml");
    const juce::File scanLogFile = cacheFile.getSiblingFile("scan-log.txt");
    ScanFolders scanFolders;
    bool cacheWriteFailed = false;
    std::unique_ptr<juce::ChildProcess> worker;
    juce::File result;
    double deadline = 0;
    juce::Time checkpointTime;
    juce::String workerDetail;
    ShellPluginProgress workerShellProgress;
    bool durableWaveCheckpoint = false;
    int next = 0, sortColumn = 1, recoveryAttempts = 0;
    bool sortAscending = true, scanPending = false;
    const bool showProgressOnDesktop, enableScanLog;
    bool autoShowProgress = false, rescanAfterCurrent = false;
    double autoShowAt = 0.0;
    std::unique_ptr<ScanProgressWindow> scanProgress;
    std::unique_ptr<ScanFoldersWindow> foldersWindow;
    std::future<ScanPlan> discovery;
    std::unique_ptr<juce::FileChooser> chooser;
};

class Window final : public juce::DocumentWindow
{
public:
    explicit Window(bool scanOnOpen = true) : DocumentWindow("VST3 Latency", juce::Colour(0xff171b22), allButtons)
    {
        setUsingNativeTitleBar(true);
        setContentOwned(new Results(scanOnOpen), false);
        setResizable(true, false);
        setResizeLimits(830, 280, 2400, 1600);
        centreWithSize(940, 560);
        setVisible(true);
        applyWindowsAppIcon(*this);
    }

    void closeButtonPressed() override { juce::JUCEApplication::getInstance()->systemRequestedQuit(); }
};

#if JUCE_WINDOWS
bool checkWindowsIcon()
{
    const auto executable = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
    const auto path = executable.getFullPathName();
    const auto iconCount = ExtractIconExW(path.toWideCharPointer(), -1, nullptr, nullptr, 0);
    if (iconCount == 0 || iconCount == static_cast<UINT>(-1))
        return false;

    Window view(false);
    const auto* peer = view.getPeer();
    if (peer == nullptr)
        return false;
    auto* handle = static_cast<HWND>(peer->getNativeHandle());
    return handle != nullptr
        && SendMessageW(handle, WM_GETICON, ICON_BIG, 0) != 0
        && SendMessageW(handle, WM_GETICON, ICON_SMALL, 0) != 0;
}
#endif

bool checkScanFolders()
{
    struct Scratch
    {
        juce::File path = juce::File::getSpecialLocation(juce::File::tempDirectory)
            .getNonexistentChildFile("vst3-latency-test-folders", "");
        ~Scratch() { path.deleteRecursively(); }
    } scratch;
    const auto included = scratch.path.getChildFile("included; custom");
    const auto excluded = scratch.path.getChildFile("excluded");
    if (included.createDirectory().failed() || excluded.createDirectory().failed())
        return false;

    const auto config = scratch.path.getChildFile("scan-folders.xml");
    const auto defaults = defaultScanFolders();
    if (defaults.empty() || readScanFolders(config) != defaults
        || !ScanFoldersPanel::checkEditing(defaults, included)
        || writeScanFolders(config, {}).failed() || !readScanFolders(config).empty())
        return false;

    const auto target = included.getChildFile("test-included.vst3");
    const auto other = excluded.getChildFile("test-excluded.vst3");
    if (target.createDirectory().failed() || other.createDirectory().failed())
        return false;
    if (writeScanFolders(config, { included }).failed())
        return false;
    const auto folders = readScanFolders(config);
    if (folders != ScanFolders { included })
        return false;
    const auto plan = discoverPlugins(folders);
    return plan.paths.size() == 1 && juce::File(plan.paths[0]) == target
        && discoverPlugins({}).paths.isEmpty();
}

bool checkScanRecovery()
{
    struct Scratch
    {
        juce::File result = juce::File::createTempFile(".xml");
        ~Scratch() { result.deleteFile(); }
    } scratch;
    juce::XmlElement interrupted("scan");
    interrupted.setAttribute("phase", "measuring");
    interrupted.setAttribute("next", 1);
    interrupted.setAttribute("active", true);
    auto* row = interrupted.createNewChildElement("plugin");
    row->setAttribute("name", "Test shell member");
    row->setAttribute("hz44100", 441);
    if (!writeCheckpoint(scratch.result, interrupted))
        return false;

    const auto exe = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
    juce::ChildProcess child;
    if (!child.start(juce::StringArray { exe.getFullPathName(), workerFlag,
                                        scratch.result.withFileExtension(".vst3").getFullPathName(),
                                        scratch.result.getFullPathName() }, 0))
        return false;
    if (!child.waitForProcessToFinish(15000))
    {
        child.kill();
        return false;
    }
    const auto recovered = juce::parseXML(scratch.result);
    if (child.getExitCode() != 0 || recovered == nullptr || recovered->getStringAttribute("phase") != "done"
        || recovered->getIntAttribute("interrupted") != 1 || recovered->getIntAttribute("next") != 2)
        return false;
    const auto* plugin = recovered->getChildElement(0);
    return plugin != nullptr && plugin->getIntAttribute("hz44100") == 441
        && !plugin->hasAttribute("hz88200") && plugin->getStringAttribute("diagnostic").isNotEmpty();
}

bool checkWavesInstalled()
{
    struct Scratch
    {
        juce::File path = juce::File::getSpecialLocation(juce::File::tempDirectory)
            .getNonexistentChildFile("vst3-latency-test-waves", "");
        ~Scratch() { path.deleteRecursively(); }
    } scratch;
    const auto root = scratch.path.getChildFile("Waves");
    const auto v17 = root.getChildFile("Plug-Ins V17");
    const auto v16 = root.getChildFile("Plug-Ins V16");
    const auto waves17 = root.getChildFile("WaveShells V17").getChildFile("WaveShell1-VST3 17.1_x64.vst3");
    const auto wavesUnknown = root.getChildFile("WaveShells V17").getChildFile("WaveShell1-VST3.vst3");
    const auto cla = v17.getChildFile("CLA-2A.bundle");
    if (cla.createDirectory().failed() || v17.getChildFile("Waves Tune.bundle").createDirectory().failed()
        || v17.getChildFile("H-Reverb.bundle").createDirectory().failed()
        || v16.getChildFile("C6.bundle").createDirectory().failed())
        return false;

    const juce::Array<juce::File> roots { root };
    const auto first = wavesInventory::read(waves17, roots);
    if (first.directory != v17 || first.version != 17 || first.bundles != 3
        || !first.contains("CLA-2A Mono") || !first.contains("Waves Tune Mono/Stereo")
        || !first.contains("H-Reverb Long Stereo") || first.contains("Waves Tune Real-Time Stereo")
        || first.contains("C6 stereo") || first.contains("CLA-76 Stereo")
        || !wavesInventory::read(wavesUnknown, roots).ambiguous)
        return false;

    const auto oldSignature = bundleSignature(waves17);
    if (!cla.deleteRecursively())
        return false;
    const auto second = wavesInventory::read(waves17, roots);
    return second.bundles == 2 && !second.contains("CLA-2A Stereo")
        && second.fingerprint != first.fingerprint
        && bundleSignature(waves17) != oldSignature;
}

class App final : public juce::JUCEApplication
{
public:
    const juce::String getApplicationName() override { return "VST3 Latency"; }
    const juce::String getApplicationVersion() override { return "1.4.5"; }

    bool moreThanOneInstanceAllowed() override { return true; }

    void initialise(const juce::String&) override
    {
        const auto args = getCommandLineParameterArray();
       #if JUCE_WINDOWS
        if (args.size() == 1 && args[0] == "--check-windows-icon")
        {
            setApplicationReturnValue(checkWindowsIcon() ? 0 : 1);
            quit();
            return;
        }
       #endif
        if ((args.size() == 3 || args.size() == 5) && args[0] == workerFlag)
        {
            const auto signature = args.size() == 5 ? args[3] : juce::String{};
            const bool skipActive = args.size() == 3 || args[4] == "skip-active";
            bundleScanner = std::make_unique<BundleScanner>(args[1], juce::File(args[2]), signature, skipActive);
            return;
        }
        if (args.size() == 1 && args[0] == "--check-scan-recovery")
        {
            setApplicationReturnValue(checkScanRecovery() ? 0 : 1);
            quit();
            return;
        }
        if (args.size() == 1 && args[0] == "--check-waves-installed")
        {
            setApplicationReturnValue(checkWavesInstalled() ? 0 : 1);
            quit();
            return;
        }
        if (args.size() == 1 && args[0] == "--check-scan-folders")
        {
            setApplicationReturnValue(checkScanFolders() ? 0 : 1);
            quit();
            return;
        }
        if (args.size() == 1 && args[0] == "--check-scan-progress")
        {
            setApplicationReturnValue(Results::checkScanProgress() ? 0 : 1);
            quit();
            return;
        }
        if (args.size() == 1 && args[0] == "--check-filter-layout")
        {
            setApplicationReturnValue(Results::checkFilterLayout() ? 0 : 1);
            quit();
            return;
        }
        if (args.size() == 1 && args[0] == "--check-filters")
        {
            const Row delay { "Tape Delay", "Example", cleanCategory("Fx|Delay"), {}, { 441, 882 } };
            const Row other { "Tape Delay", "Example Audio", cleanCategory("Fx|Delay|Stereo"), {}, { 0, 0 } };
            const Row duplicate { "Reverb", "example", cleanCategory("Instrument|Piano"), {}, { 0, 0 } };
            const std::vector<Row> testRows { other, duplicate, delay };
            const auto vendors = completeFilter(testRows, 1, "e");
            const auto categories = completeFilter(testRows, 2, "D");
            const std::array<juce::String, 3> queries { "tape", "EXAMPLE", "delay" };
            const bool ok = matchesFilters(delay, queries) && matchesFilters(other, queries)
                            && !matchesFilters(other, queries, { false, true, true })
                            && matchesFilters(delay, queries, { false, true, true })
                            && matchesFilters(other, {}) && !matchesFilters(delay, { "missing", {}, {} })
                            && cleanCategory("fx|Reverb") == "Reverb"
                            && cleanCategory("Instrument|Piano") == "Instrument|Piano"
                            && vendors.size() == 2 && vendors[0].equalsIgnoreCase("Example")
                            && vendors[1] == "Example Audio"
                            && categories.size() == 2 && categories[0] == "Delay" && categories[1] == "Delay|Stereo"
                            && completeFilter(testRows, 2, {}).isEmpty()
                            && completeFilter(testRows, 0, "t").isEmpty()
                            && rowCountText(1, 2) == utf8("Показано 1 из 2")
                            && rowCountText(0, 2) == utf8("Показано 0 из 2");
            setApplicationReturnValue(ok ? 0 : 1);
            quit();
            return;
        }
        if (args.size() == 2 && args[0] == "--check-export")
        {
            const juce::File directory(args[1]);
            const std::vector<Row> example {
                { "Test & XML", "Example", cleanCategory("Fx|Delay"), {}, { 441, 353 } },
                { "Rounds down", "Example", "Delay", {}, { 0, 175 } },
                { "Rounds up", "Example", "Delay", {}, { 0, 176 } },
                { "Missing", "Example", "Delay", {}, { -1, -1 } }
            };
            const bool saved = saveResults(directory.getChildFile("results.xlsx"), example, 1);
            setApplicationReturnValue(saved ? 0 : 1);
            quit();
            return;
        }
        window = std::make_unique<Window>();
    }

    void shutdown() override
    {
        bundleScanner.reset();
        window.reset();
    }

private:
    std::unique_ptr<BundleScanner> bundleScanner;
    std::unique_ptr<Window> window;
};
}

START_JUCE_APPLICATION(App)
