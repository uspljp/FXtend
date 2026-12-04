#include "PluginTestSupport.h"
#include "TestHost.h"
#include "engine/FxTemplates.h"
#include "preset/FactoryPresets.h"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iterator>
#include <memory>
#include <new>
#include <thread>
#include <vector>

#if JUCE_WINDOWS
 #include <malloc.h>
 #include <windows.h>
#else
 #include <pthread.h>
#endif

// ---------------------------------------------------------------------------
// Counts what the watched thread does to the heap while an AllocationWatch is alive.
//
// Two nets, because either alone has a hole:
//  - operator new is replaced for the whole test program. That works under the
//    sanitizers too, but does not see malloc called directly (juce::MidiMessage
//    does that for long messages, juce::HeapBlock and realloc do it everywhere).
//  - macOS calls `malloc_logger` for every malloc, calloc, realloc and free of
//    the default allocator, whoever makes the call. That sees everything, frees
//    included - except under AddressSanitizer / ThreadSanitizer, which have an
//    allocator of their own and never call it. The first test below finds out
//    which is the case and says so, instead of passing blindly.
//
// Not seen by either: locks, system calls, memory mapped directly.
//
// Which thread is watched is kept in an atomic and compared with pthread_self(),
// not in a thread_local: the hook runs on every thread of the process, and the
// first touch of a thread_local on a thread can itself allocate (dyld's
// _tlv_get_addr calls calloc), which calls the hook again. On x86_64 under
// Rosetta 2 that recursion used the whole stack and the test run hung
// (CheebowAudioKit docs/FXTEND_RELEASE_CANDIDATE_REPORT.md section 4.3).
// pthread_self() reads the thread's own register and never allocates.
// ---------------------------------------------------------------------------
#if JUCE_MAC
extern "C" void (*malloc_logger) (uint32_t type, uintptr_t arg1, uintptr_t arg2, uintptr_t arg3, uintptr_t result, uint32_t numHotFramesToSkip);
#endif

namespace
{
    // The watched thread's identity, in the form the system gives it. What
    // matters is that asking for your own costs nothing: no allocation, no
    // lock, no first touch of anything (see the note above). On Windows
    // that is the thread id; elsewhere, the pthread handle.

   #if JUCE_WINDOWS
    using WatchedThread = DWORD;

    WatchedThread thisThread() noexcept                 { return ::GetCurrentThreadId(); }
    bool isThisThread (WatchedThread thread) noexcept   { return thread == ::GetCurrentThreadId(); }
   #else
    using WatchedThread = pthread_t;

    WatchedThread thisThread() noexcept                 { return ::pthread_self(); }
    bool isThisThread (WatchedThread thread) noexcept   { return ::pthread_equal (thread, ::pthread_self()) != 0; }
   #endif

    std::atomic<bool> watchingAThread { false };
    std::atomic<WatchedThread> watchedThread {};
    std::atomic<int> watchedAllocations { 0 };

    /** Whether the calling thread is the watched one. Allocates nothing and touches no thread_local. */
    bool onWatchedThread() noexcept
    {
        return watchingAThread.load (std::memory_order_acquire)
            && isThisThread (watchedThread.load (std::memory_order_relaxed));
    }

    void* allocate (std::size_t size)
    {
        if (onWatchedThread())
            ++watchedAllocations;

        if (void* memory = std::malloc (size > 0 ? size : 1))
            return memory;

        throw std::bad_alloc();
    }

    void* allocateAligned (std::size_t size, std::align_val_t alignment)
    {
        if (onWatchedThread())
            ++watchedAllocations;

        void* memory = nullptr;

       #if JUCE_WINDOWS
        memory = ::_aligned_malloc (size > 0 ? size : 1, std::max (sizeof (void*), (std::size_t) alignment));

        if (memory == nullptr)
            throw std::bad_alloc();
       #else
        if (posix_memalign (&memory, std::max (sizeof (void*), (std::size_t) alignment), size > 0 ? size : 1) != 0)
            throw std::bad_alloc();
       #endif

        return memory;
    }

    /** Frees what allocateAligned made. On Windows the aligned allocation
        has its own free, and its memory must not meet the plain one. */
    void freeAligned (void* memory) noexcept
    {
       #if JUCE_WINDOWS
        ::_aligned_free (memory);
       #else
        std::free (memory);
       #endif
    }

   #if JUCE_MAC
    void countHeapEvent (uint32_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uint32_t)
    {
        if (onWatchedThread())
            ++watchedAllocations;
    }
   #endif

    /** While one of these is alive, everything the thread that made it does to the
        heap is counted; what other threads do is not. One at a time. */
    struct AllocationWatch
    {
        AllocationWatch()
        {
            watchingAThread.store (false, std::memory_order_release);
            watchedAllocations = 0;

           #if JUCE_MAC
            previous = malloc_logger;
            malloc_logger = countHeapEvent;
           #endif

            watchedThread.store (thisThread(), std::memory_order_relaxed);
            watchingAThread.store (true, std::memory_order_release);
        }

        ~AllocationWatch()
        {
            watchingAThread.store (false, std::memory_order_release);

           #if JUCE_MAC
            malloc_logger = previous;
           #endif
        }

        static int count() { return watchedAllocations.load(); }

       #if JUCE_MAC
        void (*previous) (uint32_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uint32_t) = nullptr;
       #endif
    };

    /** Whether a malloc and a free made directly, behind operator new's back, are seen here. */
    bool seesDirectHeapCalls()
    {
        const AllocationWatch watch;
        void* volatile direct = std::malloc (64);
        std::free (direct);
        return AllocationWatch::count() >= 2;
    }
}

void* operator new (std::size_t size)                                   { return allocate (size); }
void* operator new[] (std::size_t size)                                 { return allocate (size); }
void* operator new (std::size_t size, std::align_val_t alignment)       { return allocateAligned (size, alignment); }
void* operator new[] (std::size_t size, std::align_val_t alignment)     { return allocateAligned (size, alignment); }
void operator delete (void* memory) noexcept                            { std::free (memory); }
void operator delete[] (void* memory) noexcept                          { std::free (memory); }
void operator delete (void* memory, std::size_t) noexcept               { std::free (memory); }
void operator delete[] (void* memory, std::size_t) noexcept             { std::free (memory); }
void operator delete (void* memory, std::align_val_t) noexcept          { freeAligned (memory); }
void operator delete[] (void* memory, std::align_val_t) noexcept        { freeAligned (memory); }
void operator delete (void* memory, std::size_t, std::align_val_t) noexcept    { freeAligned (memory); }
void operator delete[] (void* memory, std::size_t, std::align_val_t) noexcept  { freeAligned (memory); }

using namespace fxtend;
using namespace fxtest;

namespace
{
    /** A demanding patch: every synth layer, four sample layers, delay and reverb. */
    Patch heavyPatch()
    {
        Patch patch = makeTemplate (FxType::impact);
        patch.tailMode = TailMode::natural;
        patch.master.delayMix = 0.3f;
        patch.master.reverbMix = 0.3f;
        patch.master.highPassHz = 40.0f;
        patch.master.lowPassHz = 16000.0f;
        patch.master.tiltDb = 1.5f;
        patch.master.drive = 0.2f;

        for (size_t i = 0; i < patch.samples.size(); ++i)
        {
            patch.samples[i].enabled = 1.0f;
            patch.samples[i].mode = (float) i;      // one of each mode
            patch.samples[i].levelDb = -12.0f;
        }

        return patch;
    }
}

TEST_CASE ("The allocation watch used by these tests does notice allocations", "[realtime]")
{
    std::vector<float> buffer;
    volatile std::size_t size = 4096;

    {
        const AllocationWatch watch;
        buffer.resize (size);
    }

    REQUIRE (AllocationWatch::count() >= 1);

    {
        const AllocationWatch watch;
        buffer[0] = 1.0f;           // no allocation here
    }

    REQUIRE (AllocationWatch::count() == 0);
}

TEST_CASE ("The allocation watch also notices malloc and free called directly", "[realtime]")
{
    if (! seesDirectHeapCalls())
    {
        // Under AddressSanitizer / ThreadSanitizer. The tests below still
        // count operator new; direct calls are checked in the normal build.
        WARN ("malloc_logger is not called in this build: direct malloc / free are NOT being checked here");
        return;
    }

    {
        const AllocationWatch watch;
        void* volatile memory = std::calloc (4, 16);
        memory = std::realloc (memory, 4096);
        std::free (memory);
    }

    REQUIRE (AllocationWatch::count() >= 3);

    {
        // What a long MIDI message costs when it is turned into a juce::MidiMessage.
        const juce::uint8 dump[512] = {};
        volatile int size = 0;
        const AllocationWatch watch;
        const auto message = juce::MidiMessage::createSysExMessage (dump, (int) sizeof (dump));
        size = message.getRawDataSize() + (int) message.getRawData()[1];
        juce::ignoreUnused (size);
    }

    REQUIRE (AllocationWatch::count() >= 2);        // the malloc and the free

    {
        const AllocationWatch watch;
        volatile float value = 1.0f;
        value = value + 1.0f;
    }

    REQUIRE (AllocationWatch::count() == 0);
}

TEST_CASE ("The allocation watch counts only its own thread, also while new threads first use the heap", "[realtime]")
{
    // What the watched thread does here, the same every time.
    const auto ownHeapWork = []
    {
        void* volatile direct = std::malloc (64);
        std::free (direct);
        auto owned = std::make_unique<int[]> (8);
        owned[0] = 1;
    };

    int alone = 0;
    {
        const AllocationWatch watch;
        ownHeapWork();
        alone = AllocationWatch::count();
    }

    // Threads whose first use of the heap, and of a thread_local, happens while
    // the hook is installed: what used to recurse.
    constexpr int numThreads = 8;
    std::atomic<int> phase { 0 }, ready { 0 };
    std::vector<std::thread> threads;
    threads.reserve (numThreads);

    for (int t = 0; t < numThreads; ++t)
        threads.emplace_back ([&phase, &ready, t]
        {
            while (phase.load() == 0)
                std::this_thread::yield();

            thread_local std::vector<int> local;     // first touch on this thread
            local.push_back (t);

            for (int round = 0; phase.load() < 3; ++round)
            {
                void* volatile direct = std::calloc (4, 16 + (size_t) (round % 64));
                direct = std::realloc (direct, 4096);
                std::free (direct);
                auto owned = std::make_unique<float[]> (32);
                local.push_back ((int) owned[0]);
                local.clear();

                if (round == 50)
                    ++ready;
            }
        });

    int whileOthersStarted = -1, whileOthersAllocate = -1;

    {
        const AllocationWatch watch;
        phase = 1;

        while (ready.load() < numThreads)       // waits without touching the heap
            std::this_thread::yield();

        whileOthersStarted = AllocationWatch::count();
    }

    {
        const AllocationWatch watch;
        ownHeapWork();
        whileOthersAllocate = AllocationWatch::count();
    }

    phase = 3;

    for (auto& thread : threads)
        thread.join();

    INFO ("alone " << alone << ", while others started " << whileOthersStarted << ", while others allocate " << whileOthersAllocate);
    REQUIRE (alone >= 1);                           // the negative control: an allocation is seen
    REQUIRE (whileOthersStarted == 0);              // the other threads' heap use is not counted
    REQUIRE (whileOthersAllocate == alone);         // and none of this thread's is missed

    if (seesDirectHeapCalls())
        REQUIRE (alone >= 3);                       // malloc and free through the hook, operator new
}

TEST_CASE ("The engine never allocates memory while processing", "[realtime]")
{
    const auto sample = makeSineSample (2.0, 220.0);
    const auto stretched = makeSineSample (1.875, 220.0);

    FxEngine engine;
    EngineSettings settings;
    settings.lengthValue = 1.0;
    settings.retrigger = RetriggerMode::overlap;
    engine.setSettings (settings);
    engine.setPatch (heavyPatch());
    engine.prepare (48000.0, 512);

    juce::AudioBuffer<float> buffer (2, 512);
    juce::MidiBuffer midi, noMidi;
    midi.ensureSize (256);
    midi.addEvent (juce::MidiMessage::noteOn (1, 60, (juce::uint8) 100), 17);
    midi.addEvent (juce::MidiMessage::noteOff (1, 60), 200);

    SampleSources sources;

    for (auto& source : sources)
        source = { sample.get(), stretched.get() };

    const auto& presets = getFactoryPresets();
    TransportState transport;
    transport.isPlaying = true;
    transport.hasPpq = transport.hasBpm = transport.hasTimeSig = true;
    transport.bpm = 128.0;

    int allocations = 0;

    for (int block = 0; block < 1500; ++block)
    {
        // Everything a host and a user can throw at it: retriggers, tempo
        // changes, loop jumps, stop/start, preset changes, samples coming and going.
        transport.bpm = block > 600 ? 97.5 : 128.0;
        transport.isPlaying = block < 1000 || block > 1040;
        transport.ppq = (block == 400 ? 0.0 : transport.ppq) + 512 * transport.bpm / (60.0 * 48000.0);

        if (block % 200 == 150)
        {
            Patch next = presets[(size_t) (block / 200) % presets.size()].patch;
            next.samples = heavyPatch().samples;
            engine.setPatch (next);
        }

        const bool withSamples = block % 300 < 250;

        const AllocationWatch watch;
        engine.setSampleSources (withSamples ? sources : SampleSources {});
        engine.process (buffer, block % 12 == 0 ? midi : noMidi, transport);
        allocations += AllocationWatch::count();
    }

    REQUIRE (allocations == 0);
}

TEST_CASE ("The plugin's audio callback never allocates memory", "[realtime][plugin]")
{
    juce::ScopedJuceInitialiser_GUI gui;
    TempStorage storage;
    FXtendAudioProcessor processor (storage.root);
    FakePlayHead playHead;

    const auto file = storage.root.getChildFile ("layer.wav");
    writeSineFile (file, 2.0, 220.0);
    REQUIRE (processor.loadSample (0, file).wasOk());
    REQUIRE (processor.loadPreset (processor.getPresetManager().indexOf ("Impact 01 Deep")).wasOk());
    REQUIRE (processor.loadSample (1, file).wasOk());

    processor.setPlayHead (&playHead);
    processor.setPlayConfigDetails (0, 2, 48000.0, 256);
    processor.prepareToPlay (48000.0, 256);

    juce::AudioBuffer<float> buffer (2, 256);
    juce::MidiBuffer midi;
    midi.ensureSize (256);

    int allocations = 0;

    for (int block = 0; block < 2000; ++block)
    {
        midi.clear();

        if (block % 40 == 0)
            midi.addEvent (juce::MidiMessage::noteOn (1, 48 + block % 12, (juce::uint8) 110), block % 256);

        // Meanwhile the "user" turns knobs and swaps samples on the message thread.
        if (block % 97 == 0)
            setParameter (processor, ParamIDs::macro (block % numMacros), (float) (block % 10) / 10.0f);

        if (block == 700)
            processor.clearSample (1);

        if (block == 900)
            REQUIRE (processor.loadSample (2, file).wasOk());

        if (block % 50 == 0)
            processor.updateStretchRequests();

        {
            const AllocationWatch watch;
            processor.processBlock (buffer, midi);
            allocations += AllocationWatch::count();
        }

        playHead.ppq += 256 * playHead.bpm / (60.0 * 48000.0);
    }

    processor.setPlayHead (nullptr);
    REQUIRE (processor.waitForStretches (60000));
    REQUIRE (allocations == 0);
}

TEST_CASE ("The engine never allocates or frees memory in blocks longer than announced, or with long MIDI messages", "[realtime][blocksize]")
{
    // LEGACY-003. The host announced 64 samples; it sends up to 8192.
    const auto sample = makeSineSample (2.0, 220.0);
    const auto stretched = makeSineSample (1.875, 220.0);

    FxEngine engine;
    EngineSettings settings;
    settings.lengthValue = 1.0;
    settings.retrigger = RetriggerMode::overlap;
    engine.setSettings (settings);
    engine.setPatch (heavyPatch());
    engine.prepare (48000.0, 64);

    // Everything the test itself needs is made before the watch starts.
    constexpr int largestBlock = 8192;
    juce::AudioBuffer<float> storage (2, largestBlock);

    // A SysEx dump far longer than any note message, before, between and after notes.
    std::vector<juce::uint8> dump (6000, 0x11);
    dump.front() = 0xf0;
    dump.back() = 0xf7;

    juce::MidiBuffer midi, noMidi;
    midi.ensureSize (65536);
    midi.addEvent (dump.data(), (int) dump.size(), 0);
    midi.addEvent (juce::MidiMessage::noteOn (1, 60, (juce::uint8) 100), 17);
    midi.addEvent (dump.data(), (int) dump.size(), 18);
    midi.addEvent (juce::MidiMessage::noteOff (1, 60), 40);
    midi.addEvent (juce::MidiMessage::noteOn (2, 64, (juce::uint8) 90), 3000);       // beyond the announced length
    midi.addEvent (juce::MidiMessage::allNotesOff (1), 5000);
    midi.addEvent (dump.data(), (int) dump.size(), 8000);

    SampleSources sources;

    for (auto& source : sources)
        source = { sample.get(), stretched.get() };

    TransportState transport;
    transport.hasPpq = transport.hasBpm = transport.hasTimeSig = true;
    transport.bpm = 128.0;

    const int blockSizes[] = { 8192, 64, 1, 4096, 65, 3, 1000, 16, 8192, 2, 513, 128 };
    int allocations = 0;
    float peak = 0.0f;

    for (int block = 0; block < 600; ++block)
    {
        const int numSamples = blockSizes[block % (int) std::size (blockSizes)];
        transport.isPlaying = block < 400 || block > 420;       // the host stops and starts
        transport.ppq += numSamples * transport.bpm / (60.0 * 48000.0);
        juce::AudioBuffer<float> buffer (storage.getArrayOfWritePointers(), 2, numSamples);      // no allocation: refers to `storage`

        {
            const AllocationWatch watch;
            engine.setSampleSources (block % 7 != 6 ? sources : SampleSources {});
            engine.process (buffer, block % 5 == 0 ? midi : noMidi, transport);
            allocations += AllocationWatch::count();
        }

        peak = std::max (peak, buffer.getMagnitude (0, numSamples));
    }

    REQUIRE (peak > 0.01f);         // it was really playing
    REQUIRE (allocations == 0);
}

TEST_CASE ("The plugin's audio callback never allocates or frees memory in blocks longer than announced", "[realtime][blocksize][plugin]")
{
    juce::ScopedJuceInitialiser_GUI gui;
    TempStorage storage;
    FXtendAudioProcessor processor (storage.root);
    FakePlayHead playHead;

    const auto file = storage.root.getChildFile ("layer.wav");
    writeSineFile (file, 2.0, 220.0);
    REQUIRE (processor.loadPreset (processor.getPresetManager().indexOf ("Impact 09 Cinematic")).wasOk());
    REQUIRE (processor.loadSample (0, file).wasOk());
    REQUIRE (processor.loadSample (1, file).wasOk());

    // Let the background stretch renders finish first: they hand their audio
    // over under a lock the audio thread only tries, never waits for.
    processor.updateStretchRequests();
    REQUIRE (processor.waitForStretches (60000));

    processor.setPlayHead (&playHead);
    processor.setPlayConfigDetails (0, 2, 48000.0, 32);
    processor.prepareToPlay (48000.0, 32);                  // announced: 32 samples

    constexpr int largestBlock = 4096;
    juce::AudioBuffer<float> audio (2, largestBlock);

    std::vector<juce::uint8> dump (3000, 0x22);
    dump.front() = 0xf0;
    dump.back() = 0xf7;

    juce::MidiBuffer midi;
    midi.ensureSize (65536);

    const int blockSizes[] = { 4096, 32, 1, 2048, 33, 480, 4096, 7 };
    int allocations = 0;
    float peak = 0.0f;

    for (int block = 0; block < 400; ++block)
    {
        const int numSamples = blockSizes[block % (int) std::size (blockSizes)];
        juce::AudioBuffer<float> buffer (audio.getArrayOfWritePointers(), 2, numSamples);

        midi.clear();

        if (block % 16 == 0)
        {
            midi.addEvent (dump.data(), (int) dump.size(), 0);
            midi.addEvent (juce::MidiMessage::noteOn (1, 48 + block % 12, (juce::uint8) 110), numSamples - 1);
            midi.addEvent (dump.data(), (int) dump.size(), numSamples - 1);
        }

        if (block % 61 == 0)
            setParameter (processor, ParamIDs::macro (block % numMacros), (float) (block % 10) / 10.0f);

        {
            const AllocationWatch watch;
            processor.processBlock (buffer, midi);
            allocations += AllocationWatch::count();
        }

        peak = std::max (peak, buffer.getMagnitude (0, numSamples));
        playHead.ppq += numSamples * playHead.bpm / (60.0 * 48000.0);
    }

    processor.setPlayHead (nullptr);
    REQUIRE (peak > 0.01f);
    REQUIRE (allocations == 0);
}

TEST_CASE ("Setting the master levels after a restored state costs the audio thread no memory", "[realtime][restorelevels][plugin]")
{
    // R-6: the restore itself runs on another thread and may allocate; the
    // block that acts on it must not.
    juce::ScopedJuceInitialiser_GUI gui;
    TempStorage storage;
    juce::MemoryBlock stateA, stateB;

    {
        FXtendAudioProcessor source (storage.root);
        REQUIRE (source.loadPreset (source.getPresetManager().indexOf ("Impact 09 Cinematic")).wasOk());
        source.getStateInformation (stateA);
        REQUIRE (source.loadPreset (source.getPresetManager().indexOf ("Sub Drop 04 808 Dive")).wasOk());
        setParameter (source, ParamIDs::masterGain, 6.0f);
        source.getStateInformation (stateB);
    }

    FXtendAudioProcessor processor (storage.root);
    processor.setPlayConfigDetails (0, 2, 48000.0, 256);
    processor.prepareToPlay (48000.0, 256);

    juce::AudioBuffer<float> buffer (2, 256);
    juce::MidiBuffer midi;
    midi.ensureSize (256);
    int allocations = 0;
    float peak = 0.0f;

    for (int block = 0; block < 1200; ++block)
    {
        midi.clear();

        // Restored into silence, into a sounding body, and twice in a row.
        if (block % 300 == 0 || block % 300 == 150 || block % 300 == 151)
        {
            const auto& state = (block / 150) % 2 == 0 ? stateA : stateB;
            processor.setStateInformation (state.getData(), (int) state.getSize());
        }

        if (block % 300 == 2 || block % 300 == 140)
            midi.addEvent (juce::MidiMessage::noteOn (1, 60, (juce::uint8) 100), 0);

        {
            const AllocationWatch watch;
            processor.processBlock (buffer, midi);
            allocations += AllocationWatch::count();
        }

        peak = std::max (peak, buffer.getMagnitude (0, 256));
    }

    REQUIRE (peak > 0.01f);
    REQUIRE (allocations == 0);
}

TEST_CASE ("Eight overlapping voices of a heavy patch leave plenty of CPU headroom", "[realtime][performance]")
{
    const auto sample = makeSineSample (2.0, 220.0);
    const auto stretched = makeSineSample (1.875, 220.0);

    HostSim host;
    host.blockSize = 128;

    for (int i = 0; i < 40; ++i)
        host.events.push_back ({ i * 9000, true });         // a new hit every 187 ms: 8+ voices at once

    for (auto& source : host.sources)
        source = { sample.get(), stretched.get() };

    FxEngine engine;
    EngineSettings settings;
    settings.lengthValue = 1.0;
    settings.retrigger = RetriggerMode::overlap;
    engine.setSettings (settings);
    engine.setPatch (heavyPatch());
    engine.prepare (host.sampleRate, host.blockSize);

    const long long totalSamples = 10 * 48000;
    const auto start = std::chrono::steady_clock::now();
    const auto audio = host.render (engine, totalSamples);
    const double seconds = std::chrono::duration<double> (std::chrono::steady_clock::now() - start).count();

    const double timesRealTime = ((double) totalSamples / 48000.0) / seconds;
    WARN ("8 overlapping voices, 4 synth + 4 sample layers each, with master FX: " << (int) timesRealTime << "x real time");

    REQUIRE (fxtest::peakBetween (audio, 48000, 96000) > 0.05f);

   #if defined (NDEBUG)
    REQUIRE (timesRealTime > 4.0);
   #endif
}
