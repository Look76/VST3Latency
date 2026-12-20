#pragma once

// A WaveShell advertises VST3 classes; installation is independently evidenced by
// Waves' versioned Plug-Ins V<n> folder. Do not query or infer license status.
namespace wavesInventory
{
inline bool isShell(const juce::File& module)
{
    return module.getFileName().startsWithIgnoreCase("waveshell");
}

inline int majorVersion(const juce::String& name)
{
    const int marker = name.indexOfIgnoreCase("VST3");
    if (marker < 0)
        return 0;
    const auto tail = name.substring(marker + 4).trimCharactersAtStart(" _-");
    if (tail.isEmpty() || !juce::CharacterFunctions::isDigit(tail[0]))
        return 0;
    const int version = tail.getIntValue();
    return version > 0 && version < 1000 ? version : 0;
}

inline juce::String normalise(const juce::String& name)
{
    return name.toLowerCase().retainCharacters("abcdefghijklmnopqrstuvwxyz0123456789");
}

inline juce::String canonical(juce::String key)
{
    // Exact aliases for product/component names; do not use arbitrary prefixes.
    if (key == "hrev" || key == "hreverblong") return "hreverb";
    if (key == "s1stereoimager" || key == "s1imager" || key == "s1shuffler"
        || key == "s1msmatrix") return "s1";
    if (key == "renaissancecomp" || key == "renaissancecompressor" || key == "rencomp") return "rcomp";
    if (key == "renaissancevox" || key == "renvox") return "rvox";
    if (key == "sslgmasterbusscompressor" || key == "sslgbusscompressor") return "sslcomp";
    if (key == "tunerealtime") return "wavestunerealtime";
    return key;
}

inline juce::String withoutLayout(juce::String name)
{
    const char* const suffixes[] {
        " (mono to stereo)", " (stereo to mono)", " mono to stereo", " stereo to mono",
        " (mono/stereo)", " (stereo/mono)", " mono/stereo", " stereo/mono",
        " mono-stereo", " stereo-mono", " (mono)", " (stereo)", " mono", " stereo",
        " (7.1.4)", " (7.1.2)", " (5.1)", " (7.1)", " 7.1.4", " 7.1.2", " 5.1", " 7.1"
    };
    name = name.trim();
    for (const auto* suffix : suffixes)
    {
        const juce::String text(suffix);
        if (name.endsWithIgnoreCase(text))
            return name.dropLastCharacters(text.length()).trimEnd();
    }
    return name;
}

struct Inventory
{
    juce::File directory;
    juce::StringArray names;
    juce::String fingerprint;
    int bundles = 0;
    int version = 0;
    bool ambiguous = false;

    bool contains(const juce::String& name) const
    {
        return name.isNotEmpty()
            && (names.contains(canonical(normalise(name)))
                || names.contains(canonical(normalise(withoutLayout(name)))));
    }
};

inline juce::Array<juce::File> standardRoots(const juce::File& shell)
{
    juce::Array<juce::File> roots;
    // A shell may be copied elsewhere, but a shell under the Waves install identifies its own root.
    for (auto parent = shell.getParentDirectory(); parent != juce::File();)
    {
        if (parent.getFileName().equalsIgnoreCase("Waves"))
        {
            roots.addIfNotAlreadyThere(parent);
            break;
        }
        const auto next = parent.getParentDirectory();
        if (next == parent)
            break;
        parent = next;
    }
   #if JUCE_WINDOWS
    const auto x86 = juce::SystemStats::getEnvironmentVariable("ProgramFiles(x86)", {});
    if (juce::File::isAbsolutePath(x86))
        roots.addIfNotAlreadyThere(juce::File(x86).getChildFile("Waves"));
    const auto programFiles = juce::File::getSpecialLocation(juce::File::globalApplicationsDirectory);
    if (programFiles != juce::File())
    {
        roots.addIfNotAlreadyThere(programFiles.getSiblingFile("Program Files (x86)").getChildFile("Waves"));
        roots.addIfNotAlreadyThere(programFiles.getChildFile("Waves"));
    }
   #elif JUCE_MAC
    roots.addIfNotAlreadyThere(juce::File("/Applications/Waves"));
   #endif
    return roots;
}

inline void addName(Inventory& inventory, const juce::String& name)
{
    const auto key = canonical(normalise(name));
    if (key.isNotEmpty())
        inventory.names.addIfNotAlreadyThere(key);
}

inline Inventory fromDirectory(const juce::File& directory, int version)
{
    Inventory inventory;
    inventory.directory = directory;
    inventory.version = version;
    juce::StringArray files;
    for (const auto& entry : juce::RangedDirectoryIterator(directory, false, "*",
             juce::File::findFilesAndDirectories, juce::File::FollowSymlinks::noCycles))
    {
        const auto package = entry.getFile();
        if (!package.hasFileExtension(".bundle") || !package.exists())
            continue;
        ++inventory.bundles;
        files.add(package.getFileName() + "|" + juce::String(package.getSize())
            + "|" + juce::String(package.getLastModificationTime().toMilliseconds()));
        addName(inventory, package.getFileNameWithoutExtension());

        // Optional public macOS bundle display metadata, not activation or license data.
        if (package.isDirectory())
        {
            const auto plist = package.getChildFile("Contents").getChildFile("Info.plist");
            if (plist.existsAsFile() && plist.getSize() < 262144)
                if (const auto xml = juce::parseXML(plist))
                    if (const auto* dict = xml->getChildByName("dict"))
                        for (auto* key = dict->getFirstChildElement(); key != nullptr; key = key->getNextElement())
                            if (key->hasTagName("key"))
                            {
                                const auto value = key->getAllSubText();
                                const auto* label = key->getNextElement();
                                if ((value == "CFBundleName" || value == "CFBundleDisplayName")
                                    && label != nullptr && label->hasTagName("string"))
                                    addName(inventory, label->getAllSubText());
                            }
        }
    }

    files.sort(true);
    inventory.names.sort(true);
    inventory.fingerprint = juce::String::toHexString((directory.getFullPathName()
        + "\n" + files.joinIntoString("\n") + "\n" + inventory.names.joinIntoString("\n")).hashCode64());
    return inventory;
}

inline Inventory read(const juce::File& shell, const juce::Array<juce::File>& roots)
{
    const int version = majorVersion(shell.getFileNameWithoutExtension());
    Inventory first;
    first.version = version;
    juce::Array<juce::File> candidates;
    for (const auto& root : roots)
    {
        if (version > 0)
        {
            const auto directory = root.getChildFile("Plug-Ins V" + juce::String(version));
            if (directory.isDirectory())
            {
                auto inventory = fromDirectory(directory, version);
                if (inventory.bundles > 0)
                    return inventory;
                if (first.directory == juce::File())
                    first = std::move(inventory);
            }
            continue;
        }
        if (!root.isDirectory())
            continue;
        for (const auto& entry : juce::RangedDirectoryIterator(root, false, "*", juce::File::findDirectories,
                                                               juce::File::FollowSymlinks::noCycles))
        {
            const auto directory = entry.getFile();
            const auto name = directory.getFileName();
            if (name.startsWithIgnoreCase("Plug-Ins V"))
            {
                const auto digits = name.substring(10);
                if (digits.isNotEmpty() && digits.containsOnly("0123456789"))
                    candidates.addIfNotAlreadyThere(directory);
            }
        }
    }
    if (version == 0 && candidates.size() == 1)
    {
        const auto& directory = candidates.getReference(0);
        return fromDirectory(directory, directory.getFileName().substring(10).getIntValue());
    }
    first.ambiguous = version == 0 && candidates.size() > 1;
    return first;
}

inline Inventory read(const juce::File& shell)
{
    return read(shell, standardRoots(shell));
}
}
