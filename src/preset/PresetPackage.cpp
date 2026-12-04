#include "PresetPackage.h"
#include "../engine/WavExport.h"

namespace fxtend::PresetPackage
{

namespace
{
    constexpr const char* presetEntry = "preset.json";
    constexpr const char* sampleFolder = "samples/";
    constexpr juce::int64 maxPresetBytes = PresetSerializer::maxFileBytes;
    constexpr juce::int64 maxSampleBytes = SampleManager::maxFileBytes;
}

juce::Result exportPackage (const PresetData& preset, const SampleManager& samples, const juce::File& target,
                            const OverwriteConfirmation& confirmation)
{
    // Where the samples came from on this computer is of no use to whoever
    // receives the package, and it would give away the user's folder names.
    PresetData shared = preset;

    for (auto& ref : shared.sampleRefs)
        ref.originalPath.clear();

    const auto json = PresetSerializer::toJson (shared);

    // Nothing goes into a package that importing it would refuse.
    if ((juce::int64) json.getNumBytesAsUTF8() > maxPresetBytes)
        return juce::Result::fail ("The preset is too large to put in a package.");

    juce::ZipFile::Builder builder;
    builder.addEntry (std::make_unique<juce::MemoryInputStream> (json.toRawUTF8(), json.getNumBytesAsUTF8(), true),
                      9, presetEntry, juce::Time::getCurrentTime());

    juce::StringArray added;

    for (const auto& ref : preset.sampleRefs)
    {
        if (ref.isEmpty() || added.contains (ref.id))
            continue;

        const auto file = samples.getManagedFile (ref);

        if (! file.existsAsFile())
            return juce::Result::fail ("The sample \"" + ref.name + "\" is missing, so the package would be incomplete. "
                                       "Re-link or clear it first.");

        builder.addFile (file, 0, juce::String (sampleFolder) + file.getFileName());     // audio barely compresses
        added.add (ref.id);
    }

    SafeFileWriter file (target);

    if (! file.openedOk())
        return juce::Result::fail ("The package could not be created: " + target.getFullPathName());

    {
        const auto stream = file.createStream();

        if (! builder.writeToStream (*stream, nullptr))
            return juce::Result::fail ("The package could not be written (is the disk full?).");
    }

    if (file.finish().failed())
        return juce::Result::fail ("The package could not be written (is the disk full?).");

    {
        // Read back what is on the disk before it is given its name.
        juce::ZipFile written (file.getTemporaryFile());
        PresetData readBack;
        const auto* entry = written.getEntry (presetEntry);
        const std::unique_ptr<juce::InputStream> stream (entry != nullptr ? written.createStreamForEntry (*entry) : nullptr);

        if (stream == nullptr || written.getNumEntries() != added.size() + 1
            || PresetSerializer::fromJson (stream->readEntireStreamAsString(), readBack).failed())
            return juce::Result::fail ("The package could not be written (is the disk full?).");
    }

    return describePublish (file.publish (confirmation), target);
}

juce::Result importPackage (const juce::File& package, const SampleManager& samples, PresetData& preset)
{
    if (! package.existsAsFile())
        return juce::Result::fail ("The package does not exist: " + package.getFullPathName());

    juce::ZipFile zip (package);
    const auto* presetInfo = zip.getEntry (presetEntry);

    if (presetInfo == nullptr || presetInfo->uncompressedSize > maxPresetBytes)
        return juce::Result::fail ("This is not an FXtend preset package.");

    PresetData loaded;

    {
        const std::unique_ptr<juce::InputStream> stream (zip.createStreamForEntry (*presetInfo));

        if (stream == nullptr)
            return juce::Result::fail ("The package could not be read.");

        // The size in the zip directory is only a claim: stop reading at the limit.
        juce::MemoryBlock json;
        stream->readIntoMemoryBlock (json, (juce::int64) (maxPresetBytes + 1));

        if ((juce::int64) json.getSize() > maxPresetBytes)
            return juce::Result::fail ("This is not an FXtend preset package.");

        if (const auto result = PresetSerializer::fromJson (json.toString(), loaded); result.failed())
            return result;
    }

    // Take exactly the sample files the preset refers to, and only if their
    // contents are what the reference says they are.
    for (const auto& ref : loaded.sampleRefs)
    {
        if (ref.isEmpty())
            continue;

        const auto managed = samples.getManagedFile (ref);

        // A managed file is always named after the hash of its contents. Insist
        // on that, or a package could store one sound under another's name.
        const bool namedAfterContents = ref.id.length() == 64 && ref.id.containsOnly ("0123456789abcdef")
                                        && ref.fileName.startsWith (ref.id + ".");

        if (managed == juce::File() || managed.getFileName() != ref.fileName || ! namedAfterContents
            || ! SampleManager::hasSupportedExtension (managed))
            return juce::Result::fail ("The package refers to a sample with an invalid name.");

        if (managed.existsAsFile())
        {
            // Already on this computer - if it is what its name says it is.
            if (const auto checked = samples.checkManagedFile (ref); checked.failed())
                return checked;

            continue;
        }

        const auto* entry = zip.getEntry (juce::String (sampleFolder) + ref.fileName);

        if (entry == nullptr)
            continue;       // not included: the slot will show as missing

        if (entry->uncompressedSize > maxSampleBytes)
            return juce::Result::fail ("A sample in the package is too large.");

        const std::unique_ptr<juce::InputStream> stream (zip.createStreamForEntry (*entry));

        if (stream == nullptr)
            return juce::Result::fail ("A sample in the package could not be read.");

        if (const auto stored = samples.storeVerified (*stream, ref, maxSampleBytes); stored.failed())
            return stored;
    }

    preset = loaded;
    return juce::Result::ok();
}

} // namespace fxtend::PresetPackage
