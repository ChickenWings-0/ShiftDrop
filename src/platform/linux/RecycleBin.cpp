// The Linux side of platform/RecycleBin.h. Outputs go to the freedesktop.org Trash through GIO
// (g_file_trash), as the file manager puts them there, so Files' Trash shows them and can restore
// them. Items go back by a rename that never replaces anything (platform/Staging.h), and by GIO's
// copy-then-delete when they are on another filesystem.
#include "Utf.h"
#include "platform/Errors.h"
#include "platform/RecycleBin.h"
#include "platform/Staging.h"
#include "platform/linux/Errno.h"

#include <gio/gio.h>

#include <cerrno>
#include <filesystem>
#include <memory>
#include <system_error>

namespace sd::platform
{
    namespace
    {
        struct Unref
        {
            void operator()(GFile* f) const { g_object_unref(f); }
        };
        using File = std::unique_ptr<GFile, Unref>;

        File FileAt(const std::wstring& path) { return File(g_file_new_for_path(Narrow(path).c_str())); }

        // A GIO error in Windows' terms, as errno is (Errno.h).
        HRESULT FromError(GError* error)
        {
            int e = EIO;
            if (error && error->domain == G_IO_ERROR)
                switch (error->code)
                {
                case G_IO_ERROR_NOT_FOUND: e = ENOENT; break;
                case G_IO_ERROR_EXISTS: e = EEXIST; break;
                case G_IO_ERROR_PERMISSION_DENIED: e = EACCES; break;
                case G_IO_ERROR_NO_SPACE: e = ENOSPC; break;
                case G_IO_ERROR_READ_ONLY: e = EROFS; break;
                case G_IO_ERROR_NOT_SUPPORTED: e = ENOTSUP; break;   // a filesystem with no trash
                case G_IO_ERROR_WOULD_RECURSE: e = EXDEV; break;     // a folder on another filesystem
                case G_IO_ERROR_CANCELLED: e = ECANCELED; break;
                default: break;
                }
            if (error)
                g_error_free(error);
            return HResultOfErrno(e);
        }
    }

    const wchar_t* RecycleBinName()
    {
        return L"Trash";
    }

    HRESULT RecycleItems(const std::vector<std::wstring>& paths, HWND)
    {
        for (const auto& path : paths)
        {
            GError* error = nullptr;
            if (!g_file_trash(FileAt(path).get(), nullptr, &error))
                return FromError(error);
        }
        return S_OK;
    }

    HRESULT PutItemsBack(const std::vector<PutBack>& items, bool, HWND)
    {
        // A rename is a move into the same folder, under the old name: the same call does both.
        for (const auto& item : items)
        {
            // The original folder may have been deleted since: make it again.
            std::error_code ec;
            std::filesystem::create_directories(std::filesystem::path(Narrow(item.to)).parent_path(), ec);
            if (RenameWithoutReplacing(item.from, item.to))
                continue;
            if (errno != EXDEV)
                return LastErrorCode();
            // Another filesystem: copied, then the original deleted. Without G_FILE_COPY_OVERWRITE
            // GIO creates the new file exclusively, so nothing at `to` is ever replaced. A folder
            // can't be moved this way (G_IO_ERROR_WOULD_RECURSE).
            GError* error = nullptr;
            if (!g_file_move(FileAt(item.from).get(), FileAt(item.to).get(),
                             static_cast<GFileCopyFlags>(G_FILE_COPY_NOFOLLOW_SYMLINKS | G_FILE_COPY_ALL_METADATA), nullptr, nullptr, nullptr,
                             &error))
                return FromError(error);
        }
        return S_OK;
    }
}
