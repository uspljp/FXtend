#pragma once

#include "PluginTestSupport.h"
#include "SafeFile.h"
#include "preset/PresetManager.h"

#include <juce_cryptography/juce_cryptography.h>

#include <cstdlib>
#include <map>
#include <vector>

#if JUCE_WINDOWS
 #include <windows.h>
#else
 #include <fcntl.h>
 #include <signal.h>
 #include <spawn.h>
 #include <sys/wait.h>
 #include <unistd.h>

 extern char** environ;
#endif

namespace fxtest
{

/** Switches every injected fault off again when a test ends, however it ends. */
struct FaultGuard
{
    FaultGuard()    { fxtend::fileFaults().reset(); }
    ~FaultGuard()   { fxtend::fileFaults().reset(); }
};

/** Every file below a folder with the hash of its contents: to show that a
    failed operation changed nothing, byte for byte, and left nothing behind.
    The lock file is left out (it may be created by a failed attempt, and is
    meant to stay). */
inline std::map<juce::String, juce::String> folderContents (const juce::File& folder)
{
    std::map<juce::String, juce::String> contents;

    for (const auto& file : folder.findChildFiles (juce::File::findFiles, true))
        if (file.getFileName() != ".lock")
            contents[file.getRelativePathFrom (folder)] = juce::SHA256 (file).toHexString();

    return contents;
}

inline int countTemporaryFiles (const juce::File& folder)
{
    return folder.findChildFiles (juce::File::findFiles, true, ".fxtend-*.tmp").size();
}

/** A preset that can be told from others by one number. */
inline fxtend::PresetData markedPreset (float mark)
{
    fxtend::PresetData preset;
    preset.patch.macros = { mark, 0.5f, 0.5f, 0.5f };
    return preset;
}

inline float markOf (fxtend::PresetManager& manager, const juce::String& name)
{
    fxtend::PresetData preset;
    manager.refresh();
    REQUIRE (manager.load (manager.indexOf (name), preset).wasOk());
    return preset.patch.macros[0];
}

/** Runs this test program again as another process, to do one thing to a
    folder (see "[.child]" in PresetGuardTests.cpp). What it is to do goes in
    environment variables.

    Started with posix_spawn rather than fork: a forked copy of a program with
    several threads can hang before it gets as far as running anything, and
    these tests are about what the child does, not whether it starts. On
    Windows the child is started with CreateProcess instead, and what it is
    to do is put in this process's environment just before the start (a
    child inherits the environment as it stands at that moment) and taken
    away again straight after. */
struct ChildProcess
{
    ChildProcess (const juce::String& operation, const juce::File& folder, const juce::StringPairArray& settings = {})
    {
        result = folder.getSiblingFile ("child-" + juce::String::toHexString (juce::Random::getSystemRandom().nextInt64()) + ".txt");

       #if JUCE_WINDOWS
        juce::StringPairArray variables;
        variables.set ("OP", operation);
        variables.set ("FOLDER", folder.getFullPathName());
        variables.set ("RESULT", result.getFullPathName());

        for (const auto& key : settings.getAllKeys())
            variables.set (key, settings[key]);

        const auto wide = [] (const juce::String& text)
        {
            const auto utf16 = text.toUTF16();
            return std::wstring (reinterpret_cast<const wchar_t*> (utf16.getAddress()));
        };

        for (const auto& key : variables.getAllKeys())
            ::SetEnvironmentVariableW (wide ("FXTEND_CHILD_" + key).c_str(), wide (variables[key]).c_str());

        const auto program = juce::File::getSpecialLocation (juce::File::currentExecutableFile).getFullPathName();

        std::wstring commandLine = L"\"" + wide (program) + L"\" \"[.child]\"";

        // Nothing of the child's output is wanted here.
        SECURITY_ATTRIBUTES security {};
        security.nLength = (DWORD) sizeof (security);
        security.bInheritHandle = TRUE;

        const auto nullOutput = ::CreateFileW (L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE, &security, OPEN_EXISTING, 0, nullptr);
        const auto nullInput = ::CreateFileW (L"NUL", GENERIC_READ, FILE_SHARE_READ, &security, OPEN_EXISTING, 0, nullptr);

        STARTUPINFOW startup {};
        startup.cb = sizeof (startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdOutput = nullOutput;
        startup.hStdError = nullOutput;
        startup.hStdInput = nullInput;

        PROCESS_INFORMATION info {};

        const auto started = ::CreateProcessW (nullptr, commandLine.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &startup, &info);

        for (const auto& key : variables.getAllKeys())
            ::SetEnvironmentVariableW (wide ("FXTEND_CHILD_" + key).c_str(), nullptr);

        if (nullOutput != INVALID_HANDLE_VALUE)
            ::CloseHandle (nullOutput);

        if (nullInput != INVALID_HANDLE_VALUE)
            ::CloseHandle (nullInput);

        REQUIRE (started != 0);

        if (started != 0)
        {
            process = info.hProcess;
            ::CloseHandle (info.hThread);
        }
       #else
        // The child's environment: this one's, plus what it is asked to do.
        juce::StringArray environment;

        for (char** entry = environ; entry != nullptr && *entry != nullptr; ++entry)
            if (! juce::String (*entry).startsWith ("FXTEND_CHILD_"))
                environment.add (juce::String::fromUTF8 (*entry));

        environment.add ("FXTEND_CHILD_OP=" + operation);
        environment.add ("FXTEND_CHILD_FOLDER=" + folder.getFullPathName());
        environment.add ("FXTEND_CHILD_RESULT=" + result.getFullPathName());

        for (const auto& key : settings.getAllKeys())
            environment.add ("FXTEND_CHILD_" + key + "=" + settings[key]);

        std::vector<char*> environmentPointers;

        for (auto& entry : environment)
            environmentPointers.push_back (const_cast<char*> (entry.toRawUTF8()));

        environmentPointers.push_back (nullptr);

        const auto program = juce::File::getSpecialLocation (juce::File::currentExecutableFile).getFullPathName();
        const juce::String filter ("[.child]");
        char* const arguments[] = { const_cast<char*> (program.toRawUTF8()), const_cast<char*> (filter.toRawUTF8()), nullptr };

        // Nothing of the child's output is wanted here.
        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init (&actions);
        posix_spawn_file_actions_addopen (&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
        posix_spawn_file_actions_addopen (&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);

        const int error = posix_spawn (&pid, program.toRawUTF8(), &actions, nullptr, arguments, environmentPointers.data());
        posix_spawn_file_actions_destroy (&actions);
        REQUIRE (error == 0);
       #endif
    }

    ~ChildProcess()
    {
        kill();
        result.deleteFile();
    }

    /** Ends the child at once: it gets no chance to tidy up. */
    void kill()
    {
       #if JUCE_WINDOWS
        if (process != nullptr)
        {
            ::TerminateProcess (process, 1);
            waitForExit (10000);
        }
       #else
        if (pid > 0)
        {
            ::kill (pid, SIGKILL);
            waitForExit (10000);
        }
       #endif
    }

    bool waitForExit (int timeoutMilliseconds)
    {
        const auto deadline = juce::Time::getMillisecondCounter() + (juce::uint32) timeoutMilliseconds;

       #if JUCE_WINDOWS
        while (process != nullptr)
        {
            if (::WaitForSingleObject (process, 0) == WAIT_OBJECT_0)
            {
                ::CloseHandle (process);
                process = nullptr;
            }
            else if (juce::Time::getMillisecondCounter() >= deadline)
                return false;
            else
                juce::Thread::sleep (5);
        }

        return true;
       #else
        while (pid > 0)
        {
            int status = 0;

            if (::waitpid (pid, &status, WNOHANG) == pid)
                pid = -1;
            else if (juce::Time::getMillisecondCounter() >= deadline)
                return false;
            else
                juce::Thread::sleep (5);
        }

        return true;
       #endif
    }

    /** What the child wrote when it had done its work ("done", "failed: ..."). */
    juce::String waitForResult (int timeoutMilliseconds = 120000)
    {
        waitForExit (timeoutMilliseconds);
        return result.loadFileAsString().trim();
    }

    /** Waits until the child says it has got as far as `text`. */
    bool waitForText (const juce::String& text, int timeoutMilliseconds = 120000)
    {
        const auto deadline = juce::Time::getMillisecondCounter() + (juce::uint32) timeoutMilliseconds;

        while (juce::Time::getMillisecondCounter() < deadline)
        {
            if (result.loadFileAsString().contains (text))
                return true;

            juce::Thread::sleep (10);
        }

        return false;
    }

   #if JUCE_WINDOWS
    HANDLE process = nullptr;
   #else
    pid_t pid = -1;
   #endif
    juce::File result;
};

} // namespace fxtest
