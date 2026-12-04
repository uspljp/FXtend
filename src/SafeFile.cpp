#include "SafeFile.h"


#include <cerrno>

#include <cstdio>

#include <cstring>


#if JUCE_WINDOWS

 #include <io.h>

 #include <fcntl.h>

 #include <sys/stat.h>

 #include <windows.h>

#else

 #include <fcntl.h>

 #include <sys/file.h>

 #include <sys/stat.h>

 #include <unistd.h>

#endif


namespace fxtend
{


namespace
{

    constexpr size_t bufferSize = 64 * 1024;

    constexpr int lockWaitMilliseconds = 3000;


   #if JUCE_WINDOWS

    std::wstring widePath (const juce::File& file)
    {
        const auto path = file.getFullPathName().toUTF16();

        // The UTF-16 text is null-terminated, so the wide string can be
        // taken from it directly (counting characters would under-count
        // surrogate pairs).

        std::wstring result (reinterpret_cast<const wchar_t*> (path.getAddress()));

        // The long-path form, so deep preset folders do not meet the
        // 260-character limit of the plain form.

        if (result.size() >= 2 && result[1] == L':' && result.rfind (L"\\\\?\\", 0) != 0)
            result.insert (0, L"\\\\?\\");

        return result;
    }

   #else

    const char* pathOf (const juce::File& file)     { return file.getFullPathName().toRawUTF8(); }

   #endif


    /** What stat-like calls are reduced to, so the rest of this file does not
        care which system provided them. On Windows the identity comes from
        GetFileInformationByHandle: the CRT's stat leaves st_ino at 0, which
        would make every file "the same file" as every other. */

    struct FileInfo
    {
        bool ok = false;

        juce::uint64 device = 0, inode = 0;

        juce::int64 size = 0;

        juce::int64 modifiedSeconds = 0, modifiedNanoseconds = 0;

        juce::int64 changedSeconds = 0;     // POSIX ctime; 0 where there is none

        juce::int64 birthSeconds = 0;       // birth/creation time; 0 where unknown
    };


   #if JUCE_WINDOWS

    FileInfo infoFromHandleInfo (const BY_HANDLE_FILE_INFORMATION& info) noexcept
    {
        FileInfo result;

        result.ok = true;

        result.device = (juce::uint64) info.dwVolumeSerialNumber;

        result.inode = ((juce::uint64) info.nFileIndexHigh << 32) | (juce::uint64) info.nFileIndexLow;

        result.size = ((juce::int64) info.nFileSizeHigh << 32) | (juce::int64) info.nFileSizeLow;

        // FILETIME is 100-nanosecond units since 1601; the stamps are
        // compared with juce::Time (Unix epoch) as well as with each
        // other, so they are converted to the Unix epoch here.

        constexpr juce::uint64 filetimeEpochOffset = 116444736000000000ull;

        const auto writeTime = (((juce::uint64) info.ftLastWriteTime.dwHighDateTime << 32)
                                  | (juce::uint64) info.ftLastWriteTime.dwLowDateTime)
                                 - filetimeEpochOffset;

        result.modifiedSeconds = (juce::int64) (writeTime / 10000000u);

        result.modifiedNanoseconds = (juce::int64) (writeTime % 10000000u) * 100;

        const auto creationTime = (((juce::uint64) info.ftCreationTime.dwHighDateTime << 32)
                                     | (juce::uint64) info.ftCreationTime.dwLowDateTime)
                                    - filetimeEpochOffset;

        result.birthSeconds = (juce::int64) (creationTime / 10000000u);

        return result;
    }


    FileInfo infoFromPath (const juce::File& file) noexcept
    {
        // No access requested and every sharing mode allowed, so asking
        // about a file never collides with whoever has it open; the
        // reparse-point flag keeps this an lstat, not a stat.

        const auto handle = ::CreateFileW (widePath (file).c_str(), 0,
                                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                           nullptr, OPEN_EXISTING,
                                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);

        if (handle == INVALID_HANDLE_VALUE)
            return {};

        BY_HANDLE_FILE_INFORMATION info;

        const auto result = ::GetFileInformationByHandle (handle, &info) != 0
                                ? infoFromHandleInfo (info)
                                : FileInfo {};

        ::CloseHandle (handle);

        return result;
    }


    FileInfo infoFromDescriptor (int descriptor) noexcept
    {
        const auto handle = (HANDLE) _get_osfhandle (descriptor);

        if (handle == INVALID_HANDLE_VALUE)
            return {};

        BY_HANDLE_FILE_INFORMATION info;

        return ::GetFileInformationByHandle (handle, &info) != 0 ? infoFromHandleInfo (info) : FileInfo {};
    }

   #else

    FileInfo infoFromStat (const struct stat& info) noexcept
    {
        FileInfo result;

        result.ok = true;

        result.device = (juce::uint64) info.st_dev;

        result.inode = (juce::uint64) info.st_ino;

        result.size = (juce::int64) info.st_size;

       #if JUCE_MAC || JUCE_IOS || JUCE_BSD

        result.modifiedSeconds = (juce::int64) info.st_mtimespec.tv_sec;

        result.modifiedNanoseconds = (juce::int64) info.st_mtimespec.tv_nsec;

        result.changedSeconds = (juce::int64) info.st_ctimespec.tv_sec;

        result.birthSeconds = (juce::int64) info.st_birthtimespec.tv_sec;

       #else

        result.modifiedSeconds = (juce::int64) info.st_mtim.tv_sec;

        result.modifiedNanoseconds = (juce::int64) info.st_mtim.tv_nsec;

        result.changedSeconds = (juce::int64) info.st_ctim.tv_sec;

       #endif

        return result;
    }


    FileInfo infoFromPath (const juce::File& file) noexcept
    {
        struct stat info;

        return ::lstat (pathOf (file), &info) == 0 ? infoFromStat (info) : FileInfo {};
    }


    FileInfo infoFromDescriptor (int descriptor) noexcept
    {
        struct stat info;

        return ::fstat (descriptor, &info) == 0 ? infoFromStat (info) : FileInfo {};
    }

   #endif


    bool sameFile (const FileInfo& a, const FileInfo& b) noexcept
    {
        return a.ok && b.ok && a.device == b.device && a.inode == b.inode;
    }


    FileStamp stampOf (const FileInfo& info) noexcept
    {
        FileStamp stamp;

        stamp.exists = true;

        stamp.device = info.device;

        stamp.inode = info.inode;

        stamp.size = info.size;

        stamp.modifiedSeconds = info.modifiedSeconds;

        stamp.modifiedNanoseconds = info.modifiedNanoseconds;

        return stamp;
    }


    //==============================================================================
    // File primitives. Each one keeps the POSIX meaning the rest of this file
    // was written against, errno included, on both systems.

   #if JUCE_WINDOWS

    int errnoFromWinError (DWORD error) noexcept
    {
        switch (error)
        {
            case ERROR_FILE_NOT_FOUND:
            case ERROR_PATH_NOT_FOUND:      return ENOENT;

            case ERROR_FILE_EXISTS:
            case ERROR_ALREADY_EXISTS:     return EEXIST;

            case ERROR_ACCESS_DENIED:
            case ERROR_SHARING_VIOLATION:
            case ERROR_LOCK_VIOLATION:      return EACCES;

            case ERROR_NOT_SUPPORTED:       return ENOTSUP;

            default:                        return EIO;

        }

    }


    bool isTransientWinError (DWORD error) noexcept
    {
        // What an anti-virus scan or a momentary open elsewhere produces:
        // worth a few short retries before believing it.

        return error == ERROR_ACCESS_DENIED || error == ERROR_SHARING_VIOLATION
                || error == ERROR_LOCK_VIOLATION;
    }


   #endif


    /** The Windows opens below use CreateFileW, never the CRT's _wopen:
        the CRT opens without FILE_SHARE_DELETE, so nothing holding the
        file - including this process - could rename or remove it, and
        the publish steps would fail on files this writer itself has
        open. The handle is then adopted by the CRT (_open_osfhandle),
        so the descriptor stays an int and _write / _close / _commit
        work on it as they are. */

    /** Creates a file that must not exist yet. Returns a descriptor, or -1
        with errno set (EEXIST when the name is taken). */

    int sysOpenExclusive (const juce::File& file)
    {
       #if JUCE_WINDOWS

        const auto handle = ::CreateFileW (widePath (file).c_str(), GENERIC_WRITE,
                                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                           nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);

        if (handle == INVALID_HANDLE_VALUE)
        {
            errno = errnoFromWinError (::GetLastError());

            return -1;

        }


        const int descriptor = ::_open_osfhandle ((intptr_t) handle, _O_BINARY | _O_WRONLY);

        if (descriptor < 0)
            ::CloseHandle (handle);


        return descriptor;

       #else

        return ::open (pathOf (file), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);

       #endif
    }


    int sysOpenReadOnly (const juce::File& file)
    {
       #if JUCE_WINDOWS

        const auto handle = ::CreateFileW (widePath (file).c_str(), GENERIC_READ,
                                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

        if (handle == INVALID_HANDLE_VALUE)
        {
            errno = errnoFromWinError (::GetLastError());

            return -1;

        }


        const int descriptor = ::_open_osfhandle ((intptr_t) handle, _O_BINARY | _O_RDONLY);

        if (descriptor < 0)
            ::CloseHandle (handle);


        return descriptor;

       #else

        return ::open (pathOf (file), O_RDONLY | O_CLOEXEC);

       #endif
    }


   #if JUCE_WINDOWS
    // A lock file of the target's own name, for publishReplacing: opened (or
    // created) here, locked there, and removed again when the publish is
    // over. The same shape FolderLock already uses for a whole folder.
    int sysOpenLockFile (const juce::File& file)
    {
        const auto handle = ::CreateFileW (widePath (file).c_str(), GENERIC_READ | GENERIC_WRITE,
                                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);

        if (handle == INVALID_HANDLE_VALUE)
        {
            errno = errnoFromWinError (::GetLastError());

            return -1;
        }

        const int descriptor = ::_open_osfhandle ((intptr_t) handle, _O_RDWR);

        if (descriptor < 0)
            ::CloseHandle (handle);

        return descriptor;

    }
   #endif

    int sysOpenReadWriteCreate (const juce::File& file)
    {
       #if JUCE_WINDOWS

        const auto handle = ::CreateFileW (widePath (file).c_str(), GENERIC_READ | GENERIC_WRITE,
                                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);

        if (handle == INVALID_HANDLE_VALUE)
        {
            errno = errnoFromWinError (::GetLastError());

            return -1;

        }


        const int descriptor = ::_open_osfhandle ((intptr_t) handle, _O_BINARY | _O_RDWR);

        if (descriptor < 0)
            ::CloseHandle (handle);


        return descriptor;

       #else

        return ::open (pathOf (file), O_RDWR | O_CREAT | O_CLOEXEC, 0644);

       #endif
    }


    long sysWrite (int descriptor, const char* bytes, size_t numBytes)
    {
       #if JUCE_WINDOWS

        // _write takes an unsigned int; a larger request is written in
        // parts by the caller's loop, as a partial write on POSIX is.

        return (long) ::_write (descriptor, bytes,
                                (unsigned int) juce::jmin (numBytes, (size_t) 0x7fffffff));

       #else

        return (long) ::write (descriptor, bytes, numBytes);

       #endif
    }


    int sysSync (int descriptor)
    {
       #if JUCE_WINDOWS

        return ::_commit (descriptor);

       #else

        return ::fsync (descriptor);

       #endif
    }


    int sysClose (int descriptor)
    {
       #if JUCE_WINDOWS

        return ::_close (descriptor);

       #else

        return ::close (descriptor);

       #endif
    }


    bool sysSeek (int descriptor, juce::int64 position)
    {
       #if JUCE_WINDOWS

        return ::_lseeki64 (descriptor, position, SEEK_SET) == position;

       #else

        return ::lseek (descriptor, (off_t) position, SEEK_SET) == (off_t) position;

       #endif
    }


    /** Removes a name. Returns true when the name is gone. */

    bool sysRemove (const juce::File& file)
    {
       #if JUCE_WINDOWS

        for (int attempt = 0;; ++attempt)
        {
            if (::DeleteFileW (widePath (file).c_str()) != 0)
                return true;

            const auto error = ::GetLastError();

            if (! isTransientWinError (error) || attempt >= 3)
            {
                errno = errnoFromWinError (error);

                return false;

            }


            juce::Thread::sleep (15);

        }

       #else

        return ::unlink (pathOf (file)) == 0;

       #endif
    }


    enum class RenameOutcome { done, alreadyThere, unsupported, failed };


    /** Gives a file another name, replacing whatever has that name. */

    RenameOutcome sysRenameReplacing (const juce::File& from, const juce::File& to)
    {
       #if JUCE_WINDOWS

        for (int attempt = 0;; ++attempt)
        {
            if (::MoveFileExW (widePath (from).c_str(), widePath (to).c_str(),
                               MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0)
                return RenameOutcome::done;

            const auto error = ::GetLastError();

            if (error == ERROR_NOT_SUPPORTED || error == ERROR_INVALID_FUNCTION)
                return RenameOutcome::unsupported;

            if (! isTransientWinError (error) || attempt >= 3)
            {
                std::fprintf (stderr, "[TEMP-DEBUG] sysRenameReplacing failed, winError=%lu\n", (unsigned long) error);
                return RenameOutcome::failed;
            }

            juce::Thread::sleep (15);

        }

       #else

        return ::rename (pathOf (from), pathOf (to)) == 0 ? RenameOutcome::done : RenameOutcome::failed;

       #endif
    }


    /** Gives a file another name only if nothing has that name: the rename
        itself refuses, in one step. */

    RenameOutcome sysRenameExclusive (const juce::File& from, const juce::File& to)
    {
       #if JUCE_WINDOWS

        // Without MOVEFILE_REPLACE_EXISTING, MoveFileEx fails when the
        // destination name is taken: the same one-step refusal.

        for (int attempt = 0;; ++attempt)
        {
            if (::MoveFileExW (widePath (from).c_str(), widePath (to).c_str(), MOVEFILE_WRITE_THROUGH) != 0)
                return RenameOutcome::done;

            const auto error = ::GetLastError();

            if (error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS)
                return RenameOutcome::alreadyThere;

            if (error == ERROR_NOT_SUPPORTED || error == ERROR_INVALID_FUNCTION)
                return RenameOutcome::unsupported;

            if (! isTransientWinError (error) || attempt >= 3)
            {
                std::fprintf (stderr, "[TEMP-DEBUG] sysRenameExclusive failed, winError=%lu\n", (unsigned long) error);
                return RenameOutcome::failed;
            }

            juce::Thread::sleep (15);

        }

       #elif JUCE_MAC

        if (::renamex_np (pathOf (from), pathOf (to), RENAME_EXCL) == 0)
            return RenameOutcome::done;

        if (errno == EEXIST)
            return RenameOutcome::alreadyThere;

        if (errno == ENOTSUP || errno == EINVAL)
            return RenameOutcome::unsupported;

        return RenameOutcome::failed;

       #else

        return RenameOutcome::unsupported;

       #endif
    }


    /** Gives a file a second name, which also fails if the name is taken. */

    RenameOutcome sysHardLink (const juce::File& from, const juce::File& to)
    {
       #if JUCE_WINDOWS

        if (::CreateHardLinkW (widePath (to).c_str(), widePath (from).c_str(), nullptr) != 0)
            return RenameOutcome::done;

        const auto error = ::GetLastError();

        if (error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS)
            return RenameOutcome::alreadyThere;

        if (error == ERROR_NOT_SUPPORTED || error == ERROR_INVALID_FUNCTION
            || error == ERROR_ACCESS_DENIED || error == ERROR_PRIVILEGE_NOT_HELD)
            return RenameOutcome::unsupported;

        std::fprintf (stderr, "[TEMP-DEBUG] sysHardLink failed, winError=%lu\n", (unsigned long) error);
        return RenameOutcome::failed;

       #else

        if (::link (pathOf (from), pathOf (to)) == 0)
            return RenameOutcome::done;

        if (errno == EEXIST)
            return RenameOutcome::alreadyThere;

        if (errno == ENOTSUP || errno == EOPNOTSUPP || errno == EPERM)
            return RenameOutcome::unsupported;

        return RenameOutcome::failed;

       #endif
    }


    /** Takes an exclusive lock without waiting for ever. Returns 0, or the
        errno that stopped it (EWOULDBLOCK: someone else kept it for the
        whole wait). */

    int lockExclusively (int descriptor, int waitMilliseconds)
    {
        const auto deadline = juce::Time::getMillisecondCounter() + (juce::uint32) juce::jmax (0, waitMilliseconds);


        for (;;)
        {
            int error = fileFaults().lockError.load();


            if (error == 0)
            {
               #if JUCE_WINDOWS

                const auto handle = (HANDLE) _get_osfhandle (descriptor);

                if (handle == INVALID_HANDLE_VALUE)
                {
                    error = EBADF;
                }
                else
                {
                    // LockFileEx locks are per handle; closing the descriptor
                    // releases them, as closing releases a flock.

                    OVERLAPPED overlapped {};

                    if (::LockFileEx (handle, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                                      0, MAXDWORD, MAXDWORD, &overlapped) != 0)
                        return 0;

                    const auto winError = ::GetLastError();

                    error = winError == ERROR_LOCK_VIOLATION || winError == ERROR_SHARING_VIOLATION
                                ? EWOULDBLOCK
                                : winError == ERROR_NOT_SUPPORTED || winError == ERROR_INVALID_FUNCTION
                                      ? ENOTSUP
                                      : EACCES;
                }

               #else

                if (::flock (descriptor, LOCK_EX | LOCK_NB) == 0)
                    return 0;


                error = errno;

               #endif
            }


            if (error == EINTR)
                continue;


            if (error != EWOULDBLOCK || juce::Time::getMillisecondCounter() >= deadline)
                return error;


            juce::Thread::sleep (5);

        }

    }


    /** One attempt at the same lock, for a file that is only standing in for
        another one. Returns 0, or the errno that stopped it. */

    int lockOnce (int descriptor)
    {
       #if JUCE_WINDOWS

        const auto handle = (HANDLE) _get_osfhandle (descriptor);

        if (handle == INVALID_HANDLE_VALUE)
            return EBADF;

        OVERLAPPED overlapped {};

        if (::LockFileEx (handle, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                          0, MAXDWORD, MAXDWORD, &overlapped) != 0)
            return 0;

        const auto winError = ::GetLastError();

        return winError == ERROR_NOT_SUPPORTED || winError == ERROR_INVALID_FUNCTION ? ENOTSUP : EWOULDBLOCK;

       #else

        return ::flock (descriptor, LOCK_EX | LOCK_NB) == 0 ? 0 : errno;

       #endif
    }


    bool lockIsUnsupported (int error) noexcept
    {
        return error == ENOTSUP || error == EOPNOTSUPP;

    }


    /** Lets a lock go explicitly, just before the descriptor is closed:
        closing releases it too, but not always at once. On POSIX there is
        nothing to do - closing is the release. */

    void unlockDescriptor (int descriptor)
    {
       #if JUCE_WINDOWS

        const auto handle = (HANDLE) _get_osfhandle (descriptor);

        if (handle != INVALID_HANDLE_VALUE)
        {
            OVERLAPPED overlapped {};

            ::UnlockFileEx (handle, 0, MAXDWORD, MAXDWORD, &overlapped);

        }

       #else

        (void) descriptor;

       #endif
    }

}


FileFaults& fileFaults()
{
    static FileFaults faults;

    return faults;

}


void FileFaults::reset()
{
    failWriteAfterBytes = -1;

    failSync = false;

    failClose = false;

    failRename = false;

    temporaryNameCollisions = 0;

    lockError = 0;

    noExclusiveRename = false;

    noHardLinks = false;

    failReadBack = false;

    failUnlinkAfterLink = false;

    beforeFinalRename = nullptr;

}


bool needsExplicitReplaceQuestion (const juce::File& chosenInDialog, const juce::File& target, juce::Time now)
{
    const auto info = infoFromPath (target);


    if (! info.ok)
        return false;               // nothing there: nothing to ask about


    if (target != chosenInDialog)
        return true;                // the dialog asked about another name


    // Changed or created so recently that the dialog may not have seen it.

    constexpr juce::int64 recentMilliseconds = 5000;

    const auto changed = juce::jmax (info.modifiedSeconds, info.changedSeconds, info.birthSeconds) * 1000;

    return now.toMilliseconds() - changed < recentMilliseconds;

}


FileStamp FileStamp::of (const juce::File& file)
{
    const auto info = infoFromPath (file);


    if (! info.ok)
        return {};


    return stampOf (info);

}


//==============================================================================


class SafeFileWriter::Stream final : public juce::OutputStream
{
public:
    explicit Stream (SafeFileWriter& ownerToUse) : owner (ownerToUse) {}


    bool write (const void* data, size_t numBytes) override    { return owner.write (data, numBytes); }

    void flush() override                                      { owner.flushBuffer(); }

    juce::int64 getPosition() override                         { return owner.position; }

    bool setPosition (juce::int64 newPosition) override        { return owner.seek (newPosition); }


private:
    SafeFileWriter& owner;

};


SafeFileWriter::SafeFileWriter (const juce::File& targetToUse) : target (targetToUse)
{
    const auto folder = target.getParentDirectory();

    auto& faults = fileFaults();


    // O_EXCL: a name that is taken - by another writer or by anything else -
    // is never opened, truncated or removed; another name is tried instead.

    for (int attempt = 0; attempt < 16 && handle < 0; ++attempt)
    {
        const auto name = attempt < faults.temporaryNameCollisions.load()
                              ? juce::String (".fxtend-collision.tmp")
                              : ".fxtend-" + juce::String::toHexString (juce::Random::getSystemRandom().nextInt64()) + ".tmp";


        temporary = folder.getChildFile (name);

        handle = sysOpenExclusive (temporary);


        if (handle < 0 && errno != EEXIST)
            break;

    }


    if (handle < 0)
        temporary = juce::File();
    else
        buffer.setSize (bufferSize);

}


SafeFileWriter::~SafeFileWriter()
{
    if (handle >= 0)
        sysClose (handle);


    // Only ever this writer's own file. Once published it has another name.

    if (temporary != juce::File() && ! published)
        sysRemove (temporary);

}


std::unique_ptr<juce::OutputStream> SafeFileWriter::createStream()
{
    return std::make_unique<Stream> (*this);

}


bool SafeFileWriter::writeAll (const void* data, size_t numBytes)
{
    if (failed || handle < 0)
        return false;


    const auto* bytes = static_cast<const char*> (data);

    size_t done = 0;


    while (done < numBytes)
    {
        size_t chunk = numBytes - done;


        if (const auto limit = fileFaults().failWriteAfterBytes.load(); limit >= 0)
        {
            if (bytesWritten >= limit)
            {
                failed = true;

                return false;

            }


            chunk = (size_t) juce::jmin<juce::int64> ((juce::int64) chunk, limit - bytesWritten);

        }


        const auto written = sysWrite (handle, bytes + done, chunk);


        if (written < 0 && errno == EINTR)
            continue;


        if (written <= 0)
        {
            failed = true;

            return false;

        }


        done += (size_t) written;

        bytesWritten += (juce::int64) written;

    }


    return true;

}


bool SafeFileWriter::flushBuffer()
{
    if (buffered == 0)
        return ! failed;


    const size_t toWrite = buffered;

    buffered = 0;

    return writeAll (buffer.getData(), toWrite);

}


bool SafeFileWriter::write (const void* data, size_t numBytes)
{
    if (failed || handle < 0)
        return false;


    position += (juce::int64) numBytes;


    if (numBytes >= bufferSize)
        return flushBuffer() && writeAll (data, numBytes);


    if (buffered + numBytes > bufferSize && ! flushBuffer())
        return false;


    std::memcpy (juce::addBytesToPointer (buffer.getData(), buffered), data, numBytes);

    buffered += numBytes;

    return true;

}


bool SafeFileWriter::seek (juce::int64 newPosition)
{
    if (! flushBuffer() || handle < 0)
        return false;


    if (! sysSeek (handle, newPosition))
    {
        failed = true;

        return false;

    }


    position = newPosition;

    return true;

}


juce::Result SafeFileWriter::finish()
{
    if (finished)
        return failed ? juce::Result::fail ("The file could not be written.") : juce::Result::ok();


    if (handle < 0)
        return juce::Result::fail ("The file could not be created in " + target.getParentDirectory().getFullPathName());


    flushBuffer();


    // The sync is asked for the errors it reports (a full disk can show up
    // only here), not as a promise about power cuts.

    if (! failed && (fileFaults().failSync.load() || sysSync (handle) != 0))
        failed = true;


    const int closed = sysClose (handle);

    handle = -1;

    finished = true;


    if (closed != 0 || fileFaults().failClose.load())
        failed = true;


    return failed ? juce::Result::fail ("The file could not be written (is the disk full?).") : juce::Result::ok();

}


PublishResult SafeFileWriter::notReady() const
{
    return { PublishResult::Status::failed, "The file could not be written." };

}



PublishResult moveFileAsNew (const juce::File& from, const juce::File& to)
{
    using Status = PublishResult::Status;

    auto& faults = fileFaults();

    const auto exists = [&to] { return PublishResult { Status::targetExists, "A file with this name already exists: " + to.getFullPathName() }; };

    const auto cannot = [&to] { return PublishResult { Status::failed, "The file could not be saved to " + to.getFullPathName() }; };


    if (faults.failRename.load())
        return cannot();


    // 1. A rename that refuses to replace: one step, nothing is ever overwritten.

    if (! faults.noExclusiveRename.load())
    {
        switch (sysRenameExclusive (from, to))
        {
            case RenameOutcome::done:           return { Status::ok, {} };

            case RenameOutcome::alreadyThere:   return exists();

            case RenameOutcome::unsupported:    break;

            case RenameOutcome::failed:         return cannot();

        }

    }


    // 2. A second name for the file, which also fails if the name is taken.

    if (! faults.noHardLinks.load())
    {
        switch (sysHardLink (from, to))
        {
            case RenameOutcome::done:
            {
                if (! faults.failUnlinkAfterLink.load() && sysRemove (from))
                    return { Status::ok, {} };


                // The file now has both names. Take the new one away again so
                // that what is reported - nothing was moved - is what is there.

                if (sysRemove (to))
                    return cannot();


                // Neither name can be removed: the file is under the new name
                // (and still under the old one), and that is the truth to report.

                return { Status::ok, {} };

            }

            case RenameOutcome::alreadyThere:   return exists();

            case RenameOutcome::unsupported:    break;

            case RenameOutcome::failed:         return cannot();

        }

    }


    // 3. Disks with neither (exFAT, some network shares): take the name with
    //    an empty file of our own - which fails if the name is taken - and
    //    move the file onto that.

    const int placeholder = sysOpenExclusive (to);


    if (placeholder < 0)
        return errno == EEXIST ? exists() : cannot();


   #if JUCE_WINDOWS
    // The reserved file's identity, taken while it is open: the file is
    // closed again before the hook and the rename below (the open handle
    // itself is what both refuse to cross on this system), so the checks
    // after that compare against this snapshot, not the descriptor.
    const auto reservedInfo = infoFromDescriptor (placeholder);
   #endif

    // Is the name still our empty file? (Compared by the file itself, not by
    // its name; and "empty" guards disks that number all empty files alike.)

   #if JUCE_WINDOWS
    const auto stillOurs = [&to, reservedInfo]
    {
        const auto named = infoFromPath (to);

        return sameFile (reservedInfo, named) && named.size == 0 && reservedInfo.size == 0;

    };
   #else
    const auto stillOurs = [placeholder, &to]
    {
        const auto ours = infoFromDescriptor (placeholder);

        const auto named = infoFromPath (to);

        return sameFile (ours, named) && named.size == 0 && ours.size == 0;

    };
   #endif


    // Locked while it stands in for the real file: another FXtend that was
    // told to replace "the file of this name" waits, and then finds another file.
    // Where the disk has no locks, the check below is all there is.

    const int lockError = lockOnce (placeholder);

    bool moved = false;

   #if JUCE_WINDOWS
    // The lock has shown what it can - whether the name was contended when
    // it was taken - and the file is closed before the hook and the rename:
    // while it is open from here, another program cannot write to it (the
    // hook below stands for one) and the replacing rename is refused, the
    // open handle itself being what neither will cross on this system. The
    // identity check after the hook is the guard, as it is on disks whose
    // locks are not supported at all.
    if (lockError == 0)
        unlockDescriptor (placeholder);

    sysClose (placeholder);
   #endif

    if (lockError == 0 || lockIsUnsupported (lockError))
    {
        if (faults.beforeFinalRename)
            faults.beforeFinalRename();


        // Checked as late as possible. If something else has the name now, it
        // is not ours to replace: stop, and leave it alone.

        if (stillOurs())
            moved = sysRenameReplacing (from, to) == RenameOutcome::done;

    }

    std::fprintf (stderr, "[TEMP-DEBUG] moveFileAsNew tier3: lockError=%d moved=%d\n", lockError, (int) moved);


    // Nothing was moved: take the reserved name away again - but only if it
    // still is our empty file. Whatever else is there stays.

    if (! moved && stillOurs())
        sysRemove (to);


   #if JUCE_WINDOWS
    // (Already closed above, before the hook.)
   #else
    unlockDescriptor (placeholder);

    sysClose (placeholder);
   #endif

    return moved ? PublishResult { Status::ok, {} } : cannot();

}


PublishResult SafeFileWriter::publishAsNew()
{
    if (! finished || failed || published)
        return notReady();


    auto result = moveFileAsNew (temporary, target);

    std::fprintf (stderr, "[TEMP-DEBUG] publishAsNew: status=%d message=%s\n", (int) result.status, result.message.toRawUTF8());

    published = result.wasOk();

    return result;

}


PublishResult SafeFileWriter::publishReplacing (const FileStamp& agreed)
{
    if (! finished || failed || published)
        return notReady();


    using Status = PublishResult::Status;

    const auto changed = [this]
    {
        return PublishResult { Status::targetChanged, target.getFileName() + " was changed or removed by something else in the meantime, so it was "
                                                                             "not replaced. Nothing was written." };

    };


    if (! agreed.exists)
        return changed();


    // The lock is on the file being replaced: another FXtend about to replace
    // the same file waits here, and then finds the name stands for a different
    // file than the one it agreed to replace.

    const int existing = sysOpenReadOnly (target);


    if (existing < 0)
        return errno == ENOENT ? changed()
                               : PublishResult { Status::failed, target.getFileName() + " could not be opened, so it was not replaced." };


   #if JUCE_WINDOWS
    // On this system the lock is taken on a lock file of the target's own
    // name instead of on the target itself (the shape FolderLock already
    // uses for a folder): the target has to be closed before the rename -
    // the open handle itself is what the rename will not cross - and a lock
    // on the target would have to be let go at that same moment, so the
    // check and the rename would stop being one held step and two replacers
    // could both pass the check. The lock file's lock is held across both,
    // and the file is removed again before returning. If it cannot be
    // opened, the target itself is locked, as elsewhere.
    const juce::File lockFile (target.getFullPathName() + ".lock");

    const int lockHandle = sysOpenLockFile (lockFile);

    const int lockTarget = lockHandle >= 0 ? lockHandle : existing;

    bool existingOpen = true;
   #else
    const int lockTarget = existing;
   #endif

    PublishResult result;


    if (const int error = lockExclusively (lockTarget, lockWaitMilliseconds); error != 0)
    {
        std::fprintf (stderr, "[TEMP-DEBUG] publishReplacing: lock failed, errno=%d\n", error);
        result = { Status::failed, target.getFileName() + (lockIsUnsupported (error) ? " is on a disk without file locks, so it cannot be replaced safely. "
                                                                                       "Nothing was changed; save under a new name instead."
                                                                                     : " is in use, so it was not replaced. Nothing was changed.") };

    }
    else
    {
        const auto locked = infoFromDescriptor (existing);

        const auto named = infoFromPath (target);


        if (! sameFile (locked, named) || stampOf (named) != agreed)
        {
            std::fprintf (stderr, "[TEMP-DEBUG] publishReplacing: stamp/identity mismatch. sameFile=%d named{dev=%llu ino=%llu size=%lld mtime=%lld.%lld} agreed{dev=%llu ino=%llu size=%lld mtime=%lld.%lld}\n",
                          (int) sameFile (locked, named),
                          (unsigned long long) named.device, (unsigned long long) named.inode, (long long) named.size,
                          (long long) named.modifiedSeconds, (long long) named.modifiedNanoseconds,
                          (unsigned long long) agreed.device, (unsigned long long) agreed.inode, (long long) agreed.size,
                          (long long) agreed.modifiedSeconds, (long long) agreed.modifiedNanoseconds);
            result = changed();

        }
        else if (fileFaults().failRename.load())
        {
            std::fprintf (stderr, "[TEMP-DEBUG] publishReplacing: rename failed (failRename=%d)\n", (int) fileFaults().failRename.load());
            result = { Status::failed, "The file could not be saved to " + target.getFullPathName() };

        }
        else
        {
           #if JUCE_WINDOWS
            // The target is closed before the rename: while it is open from
            // here, the replacing rename is refused (ACCESS_DENIED, every
            // time) - the open handle itself is what the rename will not
            // cross on this system, locked or not. The lock stays held on
            // the lock file across the rename, so the identity and stamp
            // checks above and the rename are still one held step. (Where
            // the rename can cross an open file, the file itself stays
            // open and locked across it, as the design intends.)
            sysClose (existing);
            existingOpen = false;

            if (sysRenameReplacing (temporary, target) != RenameOutcome::done)
            {
                result = { Status::failed, "The file could not be saved to " + target.getFullPathName() };

            }
            else
            {
                published = true;

                result = { Status::ok, {} };

            }
           #else
            if (sysRenameReplacing (temporary, target) != RenameOutcome::done)
            {
                result = { Status::failed, "The file could not be saved to " + target.getFullPathName() };

            }
            else
            {
                published = true;

                result = { Status::ok, {} };

            }
           #endif
        }

    }


   #if JUCE_WINDOWS
    if (lockHandle >= 0)
    {
        unlockDescriptor (lockHandle);

        sysClose (lockHandle);

        sysRemove (lockFile);
    }

    if (existingOpen)
    {
        unlockDescriptor (existing);

        sysClose (existing);
    }
   #else
    unlockDescriptor (existing);

    sysClose (existing);     // releases the lock
   #endif

    return result;

}


PublishResult SafeFileWriter::publishOver()
{
    if (! finished || failed || published)
        return notReady();


    // A rename puts the new file in place in one step or leaves the old one.

    if (fileFaults().failRename.load() || sysRenameReplacing (temporary, target) != RenameOutcome::done)
        return { PublishResult::Status::failed, "The file could not be saved to " + target.getFullPathName() };


    published = true;

    return { PublishResult::Status::ok, {} };

}


//==============================================================================


FolderLock::FolderLock (const juce::File& folder, const juce::String& what, int waitMilliseconds)
{
    const auto nothingChanged = juce::String ("; nothing was changed.");


    // (Two instances creating the folder at the same moment: one is told it
    // failed, and the folder is there.)

    if (! folder.isDirectory() && folder.createDirectory().failed() && ! folder.isDirectory())
    {
        reason = what + " could not be created" + nothingChanged;

        return;

    }


    handle = sysOpenReadWriteCreate (folder.getChildFile (".lock"));


    if (handle < 0)
    {
        reason = what + " cannot be written to" + nothingChanged;

        return;

    }


    const int error = lockExclusively (handle, waitMilliseconds);


    if (error == 0)
    {
        held = true;

        return;

    }


    if (error == EWOULDBLOCK)
        reason = what + " is in use by another FXtend" + nothingChanged + " Please try again.";
    else if (lockIsUnsupported (error))
        reason = what + " is on a disk without file locks, so it cannot be changed safely" + nothingChanged;
    else if (error == ENOLCK)
        reason = "The system has no file lock to spare at the moment" + nothingChanged + " Please try again.";
    else
        reason = what + " could not be locked (error " + juce::String (error) + ")" + nothingChanged;

}


FolderLock::~FolderLock()
{
    if (handle >= 0)
    {
        unlockDescriptor (handle);

        sysClose (handle);       // releases the lock; the file itself stays

    }

}


} // namespace fxtend
