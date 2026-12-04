// LEGACY-013: nothing FXtend writes may damage a file that is already there.
// WAV exports, preset packages and managed samples all go through
// SafeFileWriter; these tests make every step of it fail and check what is
// left on the disk, byte for byte.
#include "FileTestSupport.h"
#include "TestHost.h"
#include "engine/FxTemplates.h"
#include "engine/WavExport.h"
#include "preset/PresetPackage.h"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <cerrno>
#include <thread>

using namespace fxtend;
using namespace fxtest;

namespace
{
    RenderRequest shortRequest (FxType type = FxType::riser)
    {
        RenderRequest request;
        request.patch = makeTemplate (type);
        request.settings.lengthUnit = LengthUnit::beats;
        request.settings.lengthValue = 1.0;
        request.bpm = 128.0;
        return request;
    }

    juce::int64 wavLength (const juce::File& file)
    {
        juce::WavAudioFormat format;
        const std::unique_ptr<juce::AudioFormatReader> reader (format.createReaderFor (file.createInputStream().release(), true));
        return reader != nullptr ? reader->lengthInSamples : -1;
    }

    /** Writes `text` through a SafeFileWriter up to the point of giving it a name. */
    bool writeText (SafeFileWriter& writer, const juce::String& text)
    {
        return writer.write (text.toRawUTF8(), text.getNumBytesAsUTF8()) && writer.finish().wasOk();
    }

    struct Fault
    {
        const char* name;
        std::function<void()> set;
    };

    /** Every way a write can go wrong between the first byte and the final name. */
    std::vector<Fault> everyFault()
    {
        return { { "the write stops at once",        [] { fileFaults().failWriteAfterBytes = 0; } },
                 { "the write stops after 1 byte",   [] { fileFaults().failWriteAfterBytes = 1; } },
                 { "the write stops after 100 bytes", [] { fileFaults().failWriteAfterBytes = 100; } },
                 { "the write stops after 5000 bytes", [] { fileFaults().failWriteAfterBytes = 5000; } },
                 { "the flush to disk fails",        [] { fileFaults().failSync = true; } },
                 { "the close fails",                [] { fileFaults().failClose = true; } },
                 { "the file cannot be given its name", [] { fileFaults().failRename = true; } } };
    }

    /** Behaves like a disk with neither an exclusive rename nor hard links (exFAT). */
    void likeExFat()
    {
        fileFaults().noExclusiveRename = true;
        fileFaults().noHardLinks = true;
    }
}

TEST_CASE ("A new file takes its name only if nothing has it; nothing is ever replaced by accident", "[safefile]")
{
    const FaultGuard faults;
    TempStorage storage;
    const auto target = storage.root.getChildFile ("out.txt");

    struct Disk { const char* name; bool noExclusiveRename, noHardLinks; };

    // The three ways of taking a name, for disks of decreasing ability.
    for (const auto& disk : { Disk { "exclusive rename", false, false }, Disk { "hard link", true, false }, Disk { "placeholder", true, true } })
    {
        INFO (disk.name);
        fileFaults().noExclusiveRename = disk.noExclusiveRename;
        fileFaults().noHardLinks = disk.noHardLinks;
        target.deleteFile();

        {
            SafeFileWriter writer (target);
            REQUIRE (writer.openedOk());
            REQUIRE (writeText (writer, "first"));
            REQUIRE_FALSE (target.exists());            // not under its name before it is complete
            REQUIRE (writer.publishAsNew().wasOk());
        }

        REQUIRE (target.loadFileAsString() == "first");

        {
            SafeFileWriter writer (target);
            REQUIRE (writeText (writer, "second"));
            REQUIRE (writer.publishAsNew().status == PublishResult::Status::targetExists);
        }

        REQUIRE (target.loadFileAsString() == "first");
        REQUIRE (countTemporaryFiles (storage.root) == 0);
    }
}

TEST_CASE ("A file is replaced only if it is still the file that was agreed on", "[safefile]")
{
    const FaultGuard faults;
    TempStorage storage;
    const auto target = storage.root.getChildFile ("out.txt");
    REQUIRE (target.replaceWithText ("the original"));
    const auto agreed = FileStamp::of (target);
    REQUIRE (agreed.exists);

    SECTION ("Untouched since: replaced, in one step")
    {
        SafeFileWriter writer (target);
        REQUIRE (writeText (writer, "the new one"));
        REQUIRE (writer.publishReplacing (agreed).wasOk());
        REQUIRE (target.loadFileAsString() == "the new one");
    }

    SECTION ("Rewritten by something else since: left alone")
    {
        juce::Thread::sleep (20);
        REQUIRE (target.replaceWithText ("somebody else's work"));

        SafeFileWriter writer (target);
        REQUIRE (writeText (writer, "the new one"));
        REQUIRE (writer.publishReplacing (agreed).status == PublishResult::Status::targetChanged);
        REQUIRE (target.loadFileAsString() == "somebody else's work");
    }

    SECTION ("Removed since: not made again")
    {
        REQUIRE (target.deleteFile());

        SafeFileWriter writer (target);
        REQUIRE (writeText (writer, "the new one"));
        REQUIRE (writer.publishReplacing (agreed).status == PublishResult::Status::targetChanged);
        REQUIRE_FALSE (target.exists());
    }

    SECTION ("Two writers that agreed to replace the same file: only the first does")
    {
        SafeFileWriter first (target), second (target);
        REQUIRE (writeText (first, "first"));
        REQUIRE (writeText (second, "second"));
        REQUIRE (first.publishReplacing (agreed).wasOk());
        REQUIRE (second.publishReplacing (agreed).status == PublishResult::Status::targetChanged);
        REQUIRE (target.loadFileAsString() == "first");
    }

    SECTION ("No lock to be had: nothing is replaced without one")
    {
        for (const int error : { ENOTSUP, EOPNOTSUPP, ENOLCK, EIO, EWOULDBLOCK })
        {
            INFO ("errno " << error);
            fileFaults().lockError = error;

            SafeFileWriter writer (target);
            REQUIRE (writeText (writer, "the new one"));
            const auto result = writer.publishReplacing (agreed);
            REQUIRE (result.status == PublishResult::Status::failed);
            REQUIRE (result.message.isNotEmpty());
            REQUIRE (target.loadFileAsString() == "the original");
        }
    }

    REQUIRE (countTemporaryFiles (storage.root) == 0);
}

TEST_CASE ("A temporary name that is taken is never opened, emptied or removed", "[safefile]")
{
    const FaultGuard faults;
    TempStorage storage;
    const auto target = storage.root.getChildFile ("out.txt");

    // Somebody's file has the very name the writer wants to use first.
    const auto taken = storage.root.getChildFile (".fxtend-collision.tmp");
    REQUIRE (taken.replaceWithText ("another instance is half way through this"));

    SECTION ("Another name is used")
    {
        fileFaults().temporaryNameCollisions = 3;

        {
            SafeFileWriter writer (target);
            REQUIRE (writer.openedOk());
            REQUIRE (writer.getTemporaryFile() != taken);
            REQUIRE (writeText (writer, "mine"));
            REQUIRE (writer.publishAsNew().wasOk());
        }

        REQUIRE (target.loadFileAsString() == "mine");
    }

    SECTION ("No name to be had: the write fails and touches nothing")
    {
        fileFaults().temporaryNameCollisions = 1000;

        SafeFileWriter writer (target);
        REQUIRE_FALSE (writer.openedOk());
        REQUIRE_FALSE (writer.write ("x", 1));
        REQUIRE (writer.finish().failed());
        REQUIRE_FALSE (writer.publishAsNew().wasOk());
        REQUIRE_FALSE (target.exists());
    }

    REQUIRE (taken.loadFileAsString() == "another instance is half way through this");
}

TEST_CASE ("A WAV export that fails at any point leaves the files that are there exactly as they were", "[safefile][export]")
{
    const FaultGuard faults;
    TempStorage storage;
    const auto target = storage.root.getChildFile ("Riser.wav");

    // An earlier export, and files with the names older versions used for
    // their temporary files (which they deleted before writing).
    REQUIRE (exportWav (shortRequest(), target, {}).wasOk());
    const auto oldPartial = storage.root.getChildFile ("Riser.partial.wav");
    REQUIRE (oldPartial.replaceWithText ("a file the user happens to have, with the name an old temporary file had"));
    const auto othersTemporary = storage.root.getChildFile (".fxtend-0123456789abcdef.tmp");
    REQUIRE (othersTemporary.replaceWithText ("another instance's export in progress"));

    const auto before = folderContents (storage.root);
    const auto agreed = OverwriteConfirmation::forFileTheUserChose (target);
    REQUIRE (agreed.confirmed);

    for (const auto& fault : everyFault())
    {
        INFO (fault.name);

        // Replacing the existing file, and writing a new one beside it.
        for (const bool replacing : { true, false })
        {
            fileFaults().reset();
            fault.set();

            const auto file = replacing ? target : storage.root.getChildFile ("New.wav");
            const auto result = exportWav (shortRequest (FxType::impact), file, {}, {}, replacing ? agreed : OverwriteConfirmation());

            fileFaults().reset();
            REQUIRE (result.failed());
            REQUIRE (result.getErrorMessage().isNotEmpty());
            REQUIRE (folderContents (storage.root) == before);
        }
    }

    // With nothing going wrong, the same export does replace the file - and
    // the old temporary names are still nobody's business.
    REQUIRE (wavLength (target) == 22500);              // the riser, one beat at 128 BPM
    REQUIRE (exportWav (shortRequest (FxType::impact), target, {}, {}, agreed).wasOk());
    REQUIRE (wavLength (target) > 22500);               // the impact, with its tail
    REQUIRE (oldPartial.loadFileAsString().startsWith ("a file the user happens to have"));
    REQUIRE (othersTemporary.loadFileAsString() == "another instance's export in progress");
    REQUIRE (countTemporaryFiles (storage.root) == 1);      // the other instance's
}

TEST_CASE ("An export without the user's agreement never replaces a file", "[safefile][export]")
{
    TempStorage storage;
    const auto target = storage.root.getChildFile ("Mine.wav");
    REQUIRE (target.replaceWithText ("not even a WAV, and not FXtend's to touch"));
    const auto before = folderContents (storage.root);

    const auto result = exportWav (shortRequest(), target, {});
    REQUIRE (result.failed());
    REQUIRE (result.getErrorMessage().contains ("already exists"));
    REQUIRE (folderContents (storage.root) == before);

    // The user agreed to replace a file, which then changed before the export was done.
    const auto agreed = OverwriteConfirmation::forFileTheUserChose (target);
    juce::Thread::sleep (20);
    REQUIRE (target.replaceWithText ("changed while the export was rendering"));
    const auto changed = folderContents (storage.root);

    REQUIRE (exportWav (shortRequest(), target, {}, {}, agreed).failed());
    REQUIRE (folderContents (storage.root) == changed);
}

TEST_CASE ("Exports to one file at the same time: one of them wins whole, none is mixed or lost half way", "[safefile][export][threads]")
{
    TempStorage storage;
    const auto target = storage.root.getChildFile ("Same.wav");
    constexpr int numWriters = 6;

    const auto runTogether = [&] (const OverwriteConfirmation& confirmation)
    {
        std::atomic<bool> go { false };
        std::atomic<int> succeeded { 0 };
        std::vector<std::thread> threads;

        for (int i = 0; i < numWriters; ++i)
        {
            threads.emplace_back ([&, i]
            {
                // Different lengths (whole beats, no tail), so a file can be told from the others.
                auto request = shortRequest (FxType::riser);
                request.settings.lengthValue = 1.0 + i;

                while (! go.load())
                    std::this_thread::yield();

                if (exportWav (request, target, {}, {}, confirmation).wasOk())
                    ++succeeded;
            });
        }

        go = true;

        for (auto& thread : threads)
            thread.join();

        return succeeded.load();
    };

    // As a new file: exactly one export gets the name.
    REQUIRE (runTogether ({}) == 1);
    const auto length = wavLength (target);
    REQUIRE (length > 0);
    REQUIRE (length % 22500 == 0);                      // a whole file of one of the writers
    REQUIRE (countTemporaryFiles (storage.root) == 0);

    // All agreed to replace that file: exactly one does, the rest find it changed.
    REQUIRE (runTogether (OverwriteConfirmation::forFileTheUserChose (target)) == 1);
    REQUIRE (wavLength (target) % 22500 == 0);
    REQUIRE (countTemporaryFiles (storage.root) == 0);
    REQUIRE (storage.root.getNumberOfChildFiles (juce::File::findFiles) == 1);
}

TEST_CASE ("A preset package that fails at any point leaves the files that are there as they were", "[safefile][package]")
{
    juce::ScopedJuceInitialiser_GUI gui;
    const FaultGuard faults;
    TempStorage storage, transfer;

    const auto sample = storage.root.getChildFile ("source/hit.wav");
    writeSineFile (sample, 0.5, 300.0);

    FXtendAudioProcessor processor (storage.root);
    REQUIRE (processor.loadSample (0, sample).wasOk());

    const auto package = transfer.root.getChildFile ("Pack.fxtendpack");
    REQUIRE (processor.exportPresetPackage (package).wasOk());
    REQUIRE (transfer.root.getChildFile ("Pack.partial.fxtendpack").replaceWithText ("has the name an old temporary file had"));
    const auto before = folderContents (transfer.root);
    const auto agreed = OverwriteConfirmation::forFileTheUserChose (package);

    // Without agreement the package that is there stays.
    REQUIRE (processor.exportPresetPackage (package).failed());
    REQUIRE (folderContents (transfer.root) == before);

    for (const auto& fault : everyFault())
    {
        INFO (fault.name);

        for (const bool replacing : { true, false })
        {
            fileFaults().reset();
            fault.set();
            const auto result = processor.exportPresetPackage (replacing ? package : transfer.root.getChildFile ("New.fxtendpack"),
                                                               replacing ? agreed : OverwriteConfirmation());
            fileFaults().reset();

            REQUIRE (result.failed());
            REQUIRE (folderContents (transfer.root) == before);
        }
    }

    // What was written can be read back on "another computer".
    REQUIRE (processor.exportPresetPackage (package, agreed).wasOk());
    TempStorage laptop;
    FXtendAudioProcessor receiver (laptop.root);
    REQUIRE (receiver.importPresetPackage (package).wasOk());
    REQUIRE (receiver.getSampleInfo (0).loaded);
}

TEST_CASE ("Samples reach the managed folder whole and verified, or not at all", "[safefile][samplefile]")
{
    juce::ScopedJuceInitialiser_GUI gui;
    const FaultGuard faults;
    TempStorage storage;
    const auto samples = storage.root.getChildFile ("Samples");
    const auto source = storage.root.getChildFile ("source/tone.wav");
    writeSineFile (source, 1.0, 440.0);

    SampleManager manager (samples);
    const auto id = SampleManager::hashFile (source);
    const auto managed = samples.getChildFile (id + ".wav");

    SECTION ("A copy that fails leaves nothing under the sample's name")
    {
        // Files with the name older versions used while importing: not ours.
        REQUIRE (samples.createDirectory().wasOk());
        const auto oldTemporary = samples.getChildFile (id + ".wav.importing");
        REQUIRE (oldTemporary.replaceWithText ("another, older instance is importing this"));
        const auto before = folderContents (samples);

        for (const auto& fault : everyFault())
        {
            INFO (fault.name);
            fileFaults().reset();
            fault.set();

            SampleRef ref;
            const auto result = manager.importFile (source, ref);
            fileFaults().reset();

            REQUIRE (result.failed());
            REQUIRE (ref.isEmpty());
            REQUIRE_FALSE (managed.exists());       // never a part of a file under a name that says "this is the sample"
            REQUIRE (folderContents (samples) == before);
        }

        SampleRef ref;
        REQUIRE (manager.importFile (source, ref).wasOk());
        REQUIRE (SampleManager::hashFile (managed) == id);
        REQUIRE (oldTemporary.loadFileAsString() == "another, older instance is importing this");
    }

    SECTION ("A managed copy is used again only if it is what its name says")
    {
        SampleRef ref;
        REQUIRE (manager.importFile (source, ref).wasOk());
        REQUIRE (ref.id == id);
        REQUIRE (ref.fileName == id + ".wav");
        const auto good = folderContents (samples);

        // The same sample again: the same reference, the same single file.
        SampleRef again;
        REQUIRE (manager.importFile (source, again).wasOk());
        REQUIRE (again.id == ref.id);
        REQUIRE (again.fileName == ref.fileName);
        REQUIRE (folderContents (samples) == good);

        // A managed copy cut short (as a crash during an old version's copy
        // could leave it) is reported, not played and not silently replaced.
        juce::MemoryBlock bytes;
        REQUIRE (managed.loadFileAsData (bytes));
        REQUIRE (managed.replaceWithData (bytes.getData(), bytes.getSize() / 2));
        const auto damaged = folderContents (samples);

        SampleRef refused;
        const auto result = manager.importFile (source, refused);
        REQUIRE (result.failed());
        REQUIRE (result.getErrorMessage().contains ("damaged"));
        REQUIRE (refused.isEmpty());
        REQUIRE (folderContents (samples) == damaged);
    }

    SECTION ("Bytes that are not the sample the reference names are refused")
    {
        const auto other = storage.root.getChildFile ("source/other.wav");
        writeSineFile (other, 1.0, 999.0);

        SampleRef ref;
        ref.id = id;
        ref.fileName = id + ".wav";
        ref.name = "tone.wav";

        juce::FileInputStream stream (other);
        REQUIRE (manager.storeVerified (stream, ref, SampleManager::maxFileBytes).failed());
        REQUIRE_FALSE (managed.exists());
        REQUIRE (countTemporaryFiles (samples) == 0);

        juce::FileInputStream tooLong (source);
        REQUIRE (manager.storeVerified (tooLong, ref, 1000).failed());
        REQUIRE_FALSE (managed.exists());
    }

    SECTION ("Many instances importing the same sample at once end up with one good copy")
    {
        std::atomic<bool> go { false };
        std::atomic<int> succeeded { 0 };
        std::vector<std::thread> threads;

        for (int i = 0; i < 8; ++i)
        {
            threads.emplace_back ([&]
            {
                const SampleManager own (samples);
                SampleRef ref;

                while (! go.load())
                    std::this_thread::yield();

                if (own.importFile (source, ref).wasOk() && ref.id == id)
                    ++succeeded;
            });
        }

        go = true;

        for (auto& thread : threads)
            thread.join();

        REQUIRE (succeeded.load() == 8);
        REQUIRE (SampleManager::hashFile (managed) == id);
        REQUIRE (samples.getNumberOfChildFiles (juce::File::findFiles) == 1);
    }

    SECTION ("A project whose managed copy is gone gets it back from the original, verified")
    {
        SampleRef ref;
        REQUIRE (manager.importFile (source, ref).wasOk());
        REQUIRE (managed.deleteFile());

        fileFaults().failWriteAfterBytes = 1000;
        REQUIRE_FALSE (manager.locate (ref));
        REQUIRE_FALSE (managed.exists());
        fileFaults().reset();

        REQUIRE (manager.locate (ref));
        REQUIRE (SampleManager::hashFile (managed) == id);
    }
}

TEST_CASE ("Importing a package never replaces or trusts blindly what is in the sample folder", "[safefile][package]")
{
    juce::ScopedJuceInitialiser_GUI gui;
    const FaultGuard faults;
    TempStorage studio, laptop, transfer;

    const auto sample = studio.root.getChildFile ("source/hit.wav");
    writeSineFile (sample, 0.5, 300.0);
    const auto package = transfer.root.getChildFile ("Pack.fxtendpack");
    juce::String id;

    {
        FXtendAudioProcessor processor (studio.root);
        REQUIRE (processor.loadSample (2, sample).wasOk());
        id = processor.getSampleInfo (2).ref.id;
        REQUIRE (processor.exportPresetPackage (package).wasOk());
    }

    const auto samples = laptop.root.getChildFile ("Samples");
    const auto managed = samples.getChildFile (id + ".wav");

    SECTION ("A failed copy installs nothing and loads nothing")
    {
        FXtendAudioProcessor processor (laptop.root);
        const auto nameBefore = processor.getCurrentPresetName();

        for (const auto& fault : everyFault())
        {
            INFO (fault.name);
            fileFaults().reset();
            fault.set();
            const auto result = processor.importPresetPackage (package);
            fileFaults().reset();

            REQUIRE (result.failed());
            REQUIRE_FALSE (managed.exists());
            REQUIRE (countTemporaryFiles (laptop.root) == 0);
            REQUIRE (processor.getCurrentPresetName() == nameBefore);
            REQUIRE (processor.getPresetManager().getNumPresets() == processor.getPresetManager().getNumFactoryPresets());
        }
    }

    SECTION ("A damaged copy that is already there is reported and left as it is")
    {
        REQUIRE (samples.createDirectory().wasOk());
        REQUIRE (managed.replaceWithText ("half a file"));

        FXtendAudioProcessor processor (laptop.root);
        const auto result = processor.importPresetPackage (package);
        REQUIRE (result.failed());
        REQUIRE (result.getErrorMessage().contains ("damaged"));
        REQUIRE (managed.loadFileAsString() == "half a file");
    }

    SECTION ("A good copy that is already there is used, not written again")
    {
        REQUIRE (samples.createDirectory().wasOk());
        REQUIRE (studio.root.getChildFile ("Samples").getChildFile (id + ".wav").copyFileTo (managed));
        const auto stamp = FileStamp::of (managed);

        FXtendAudioProcessor processor (laptop.root);
        REQUIRE (processor.importPresetPackage (package).wasOk());
        REQUIRE (processor.getSampleInfo (2).loaded);
        REQUIRE (FileStamp::of (managed) == stamp);
    }
}

TEST_CASE ("A WAV export in the background ends with the plugin: nothing runs on, nothing is left behind", "[safefile][export][plugin]")
{
    juce::ScopedJuceInitialiser_GUI gui;
    TempStorage storage;
    const auto target = storage.root.getChildFile ("Export.wav");

    const auto waitForResult = [] (FXtendAudioProcessor& processor, juce::Result& result, juce::File& file)
    {
        const auto deadline = juce::Time::getMillisecondCounter() + 60000u;

        while (! processor.takeWavExportResult (result, file))
        {
            REQUIRE (juce::Time::getMillisecondCounter() < deadline);
            juce::Thread::sleep (5);
        }
    };

    SECTION ("An export runs to its end and reports once; a second one has to wait its turn")
    {
        FXtendAudioProcessor processor (storage.root);
        setParameter (processor, ParamIDs::lengthValue, 16.0f);
        juce::Result result = juce::Result::ok();
        juce::File file;

        REQUIRE_FALSE (processor.takeWavExportResult (result, file));
        REQUIRE (processor.startWavExport (target, {}, {}));
        REQUIRE_FALSE (processor.startWavExport (storage.root.getChildFile ("Second.wav"), {}, {}));      // one at a time

        waitForResult (processor, result, file);
        REQUIRE (result.wasOk());
        REQUIRE (file == target);
        REQUIRE_FALSE (processor.isExportingWav());
        REQUIRE_FALSE (processor.takeWavExportResult (result, file));       // told once
        REQUIRE (wavLength (target) > 0);
        REQUIRE_FALSE (storage.root.getChildFile ("Second.wav").exists());

        // The same file again: refused unless the user agreed to replace it.
        const auto before = folderContents (storage.root);
        REQUIRE (processor.startWavExport (target, {}, {}));
        waitForResult (processor, result, file);
        REQUIRE (result.failed());
        REQUIRE (folderContents (storage.root) == before);

        REQUIRE (processor.startWavExport (target, {}, OverwriteConfirmation::forFileTheUserChose (target)));
        waitForResult (processor, result, file);
        REQUIRE (result.wasOk());
    }

    SECTION ("Removing the plugin stops an export in progress and waits for it")
    {
        const auto longSound = [] (FXtendAudioProcessor& processor)
        {
            // A long FX at the slowest tempo: about a minute and a half of audio to render.
            REQUIRE (processor.loadPreset (processor.getPresetManager().indexOf ("Impact 09 Cinematic")).wasOk());
            setParameter (processor, ParamIDs::lengthValue, 16.0f);
            setParameter (processor, ParamIDs::manualBpm, 40.0f);

            juce::AudioBuffer<float> buffer (2, 512);
            juce::MidiBuffer midi;
            processor.prepareToPlay (48000.0, 512);
            processor.processBlock (buffer, midi);          // the engine now knows the tempo
        };

        // How long this export takes when nothing stops it, on this machine and in this build.
        juce::uint32 fullTime = 0;

        {
            FXtendAudioProcessor processor (storage.root);
            longSound (processor);
            juce::Result result = juce::Result::ok();
            juce::File file;
            const auto started = juce::Time::getMillisecondCounter();
            REQUIRE (processor.startWavExport (storage.root.getChildFile ("Whole.wav"), {}, {}));
            waitForResult (processor, result, file);
            fullTime = juce::Time::getMillisecondCounter() - started;
            REQUIRE (result.wasOk());
            REQUIRE (fullTime > 100u);          // long enough to be interrupted
        }

        const auto started = juce::Time::getMillisecondCounter();

        {
            FXtendAudioProcessor processor (storage.root);
            longSound (processor);
            REQUIRE (processor.startWavExport (target, {}, {}));
            REQUIRE (processor.isExportingWav());
            juce::Thread::sleep (20);
        }   // the plugin is removed here

        // The destructor did not sit through the whole export...
        const auto untilGone = juce::Time::getMillisecondCounter() - started;
        CAPTURE (fullTime, untilGone);
        REQUIRE (untilGone < fullTime);

        // ...and when it returned, the export had ended for good: the file
        // never appears, however long one waits - twice the time it would
        // have needed, here.
        const auto deadline = juce::Time::getMillisecondCounter() + 2 * fullTime + 500u;

        while (juce::Time::getMillisecondCounter() < deadline)
        {
            REQUIRE_FALSE (target.exists());
            REQUIRE (countTemporaryFiles (storage.root) == 0);
            juce::Thread::sleep (20);
        }
    }
}

TEST_CASE ("A finished WAV that cannot be opened again to check it is an error, not a crash", "[safefile][export]")
{
    // R-1: the reader for the read-back must never be given a stream that failed to open.
    const FaultGuard faults;
    TempStorage storage;
    const auto target = storage.root.getChildFile ("Riser.wav");
    REQUIRE (exportWav (shortRequest(), target, {}).wasOk());
    const auto before = folderContents (storage.root);
    const auto agreed = OverwriteConfirmation::forFileTheUserChose (target);

    fileFaults().failReadBack = true;

    const auto replaced = exportWav (shortRequest (FxType::impact), target, {}, {}, agreed);
    const auto created = exportWav (shortRequest (FxType::impact), storage.root.getChildFile ("New.wav"), {});

    fileFaults().reset();
    REQUIRE (replaced.failed());
    REQUIRE (created.failed());
    REQUIRE (replaced.getErrorMessage().isNotEmpty());
    REQUIRE (folderContents (storage.root) == before);          // the file that was there, untouched; nothing left behind

    REQUIRE (exportWav (shortRequest (FxType::impact), target, {}, {}, agreed).wasOk());
}

TEST_CASE ("On a disk like exFAT a reserved name is only filled if it is still the reserved, empty file", "[safefile][exfat]")
{
    // R-5. The name is reserved with an empty file; what happens between
    // that and the move is played by the hook.
    const FaultGuard faults;
    TempStorage storage;
    const auto target = storage.root.getChildFile ("out.wav");

    SECTION ("Nothing interferes: the file is published, once")
    {
        likeExFat();
        bool reservedAndEmpty = false;
        fileFaults().beforeFinalRename = [&] { reservedAndEmpty = target.existsAsFile() && target.getSize() == 0; };

        {
            SafeFileWriter writer (target);
            REQUIRE (writeText (writer, "mine"));
            REQUIRE (writer.publishAsNew().wasOk());
        }

        REQUIRE (reservedAndEmpty);
        REQUIRE (target.loadFileAsString() == "mine");

        SafeFileWriter second (target);
        REQUIRE (writeText (second, "again"));
        REQUIRE (second.publishAsNew().status == PublishResult::Status::targetExists);
        REQUIRE (target.loadFileAsString() == "mine");
    }

    SECTION ("Another program swaps the reserved file for its own: its file stays, nothing is written over it")
    {
        likeExFat();
        fileFaults().beforeFinalRename = [&]
        {
            REQUIRE (target.deleteFile());
            REQUIRE (target.replaceWithText ("somebody else's file"));
        };

        {
            SafeFileWriter writer (target);
            REQUIRE (writeText (writer, "mine"));
            REQUIRE (writer.publishAsNew().status == PublishResult::Status::failed);
        }

        REQUIRE (target.loadFileAsString() == "somebody else's file");      // not replaced, and not removed afterwards
        REQUIRE (countTemporaryFiles (storage.root) == 0);
    }

    SECTION ("Another program puts an empty file of its own there: also not ours to fill or remove")
    {
        likeExFat();
        fileFaults().beforeFinalRename = [&]
        {
            REQUIRE (target.deleteFile());
            REQUIRE (storage.root.getChildFile ("spacer").replaceWithText ("x"));     // so that the new file is not given the old one's number
            REQUIRE (target.create().wasOk());
        };

        {
            SafeFileWriter writer (target);
            REQUIRE (writeText (writer, "mine"));
            REQUIRE (writer.publishAsNew().status == PublishResult::Status::failed);
        }

        REQUIRE (target.existsAsFile());
        REQUIRE (target.getSize() == 0);
    }

    SECTION ("The reserved file is removed: nothing is published, nothing is left")
    {
        likeExFat();
        fileFaults().beforeFinalRename = [&] { REQUIRE (target.deleteFile()); };

        {
            SafeFileWriter writer (target);
            REQUIRE (writeText (writer, "mine"));
            REQUIRE (writer.publishAsNew().status == PublishResult::Status::failed);
        }

        REQUIRE_FALSE (target.exists());
        REQUIRE (countTemporaryFiles (storage.root) == 0);
    }

    SECTION ("Something is written into the reserved file: it is no longer empty, so it is left alone")
    {
        likeExFat();
        fileFaults().beforeFinalRename = [&] { REQUIRE (target.appendText ("written by something else")); };

        {
            SafeFileWriter writer (target);
            REQUIRE (writeText (writer, "mine"));
            REQUIRE (writer.publishAsNew().status == PublishResult::Status::failed);
        }

        REQUIRE (target.loadFileAsString() == "written by something else");
    }

    SECTION ("An instance that meets another one's reserved, still empty sample file waits for it instead of calling it damaged")
    {
        juce::ScopedJuceInitialiser_GUI gui;
        const auto source = storage.root.getChildFile ("source/tone.wav");
        writeSineFile (source, 0.5, 440.0);
        const auto samples = storage.root.getChildFile ("Samples");
        const SampleManager first (samples), second (samples);

        likeExFat();
        juce::Result secondResult = juce::Result::fail ("not run");
        SampleRef secondRef;
        std::thread other;

        // While the first import has only reserved the name, a second one starts.
        std::atomic<bool> started { false };

        fileFaults().beforeFinalRename = [&]
        {
            if (started.exchange (true))
                return;         // (the second import comes through here too)

            other = std::thread ([&] { secondResult = second.importFile (source, secondRef); });
            juce::Thread::sleep (150);
        };

        SampleRef firstRef;
        REQUIRE (first.importFile (source, firstRef).wasOk());
        REQUIRE (other.joinable());
        other.join();

        INFO (secondResult.getErrorMessage());
        REQUIRE (secondResult.wasOk());
        REQUIRE (secondRef.id == firstRef.id);
        REQUIRE (SampleManager::hashFile (first.getManagedFile (firstRef)) == firstRef.id);
        REQUIRE (samples.getNumberOfChildFiles (juce::File::findFiles) == 1);
    }

    SECTION ("A whole export and a whole import work this way too")
    {
        juce::ScopedJuceInitialiser_GUI gui;
        likeExFat();

        REQUIRE (exportWav (shortRequest(), target, {}).wasOk());
        REQUIRE (wavLength (target) == 22500);
        REQUIRE (exportWav (shortRequest(), target, {}).failed());                 // still never over a file that is there
        REQUIRE (exportWav (shortRequest (FxType::impact), target, {}, {}, OverwriteConfirmation::forFileTheUserChose (target)).wasOk());

        const auto source = storage.root.getChildFile ("source/tone.wav");
        writeSineFile (source, 0.5, 440.0);
        SampleManager manager (storage.root.getChildFile ("Samples"));
        SampleRef ref;
        REQUIRE (manager.importFile (source, ref).wasOk());
        REQUIRE (SampleManager::hashFile (manager.getManagedFile (ref)) == ref.id);
        REQUIRE (countTemporaryFiles (storage.root) == 0);
    }
}

TEST_CASE ("A move by a second name reports what is really there when the first name cannot be removed", "[safefile]")
{
    const FaultGuard faults;
    TempStorage storage;
    const auto from = storage.root.getChildFile ("old.txt");
    const auto to = storage.root.getChildFile ("new.txt");
    REQUIRE (from.replaceWithText ("contents"));

    {
        // (Only where there are hard links: exFAT and FAT have none, and take the third way.)
        const auto probe = storage.root.getChildFile ("probe.txt");

       #if JUCE_WINDOWS
        const auto widePath = [] (const juce::File& file)
        {
            const auto utf16 = file.getFullPathName().toUTF16();
            return std::wstring (reinterpret_cast<const wchar_t*> (utf16.getAddress()));
        };

        if (::CreateHardLinkW (widePath (probe).c_str(), widePath (from).c_str(), nullptr) == 0)
       #else
        if (::link (from.getFullPathName().toRawUTF8(), probe.getFullPathName().toRawUTF8()) != 0)
       #endif
        {
            WARN ("this disk has no hard links: not checked here");
            return;
        }

        probe.deleteFile();
    }

    fileFaults().noExclusiveRename = true;      // the hard-link way
    fileFaults().failUnlinkAfterLink = true;

    // The old name could not be taken away, so the new one is taken back:
    // "nothing was moved" is then the truth.
    REQUIRE (moveFileAsNew (from, to).status == PublishResult::Status::failed);
    REQUIRE (from.loadFileAsString() == "contents");
    REQUIRE_FALSE (to.exists());

    fileFaults().failUnlinkAfterLink = false;
    REQUIRE (moveFileAsNew (from, to).wasOk());
    REQUIRE_FALSE (from.exists());
    REQUIRE (to.loadFileAsString() == "contents");
}

TEST_CASE ("Which files the user has to be asked about again before they are replaced", "[safefile][export]")
{
    // L-2: the save dialog asked about the file it returned, as it was when
    // the user pressed Save.
    TempStorage storage;
    const auto chosen = storage.root.getChildFile ("Export");
    const auto withExtension = storage.root.getChildFile ("Export.wav");
    const auto now = juce::Time::getCurrentTime();

    // Nothing there: nothing to ask.
    REQUIRE_FALSE (needsExplicitReplaceQuestion (withExtension, withExtension, now));
    REQUIRE_FALSE (needsExplicitReplaceQuestion (chosen, withExtension, now));

    REQUIRE (withExtension.replaceWithText ("an earlier export"));

    // The dialog returned another name than the one that will be written: it did not ask about this file.
    REQUIRE (needsExplicitReplaceQuestion (chosen, withExtension, now + juce::RelativeTime::minutes (10)));

    // The very file the dialog returned, there for a while: the dialog has asked.
    REQUIRE_FALSE (needsExplicitReplaceQuestion (withExtension, withExtension, now + juce::RelativeTime::minutes (10)));

    // The very file, but it appeared or changed only just now - perhaps after the dialog looked.
    REQUIRE (needsExplicitReplaceQuestion (withExtension, withExtension, juce::Time::getCurrentTime()));
}
