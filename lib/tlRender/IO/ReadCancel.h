// SPDX-License-Identifier: BSD-3-Clause
// Copyright Contributors to the tlRender project.

#pragma once

#include <tlRender/IO/Export.h>

#include <atomic>

namespace tl
{
    //! While one of these is alive, what is read on the thread it was made on
    //! is given up once the flag is set. It is for the decoders that take
    //! long over a frame: they ask isCancelled() between their steps, and
    //! throw. The others read their frame to the end.
    class TL_IO_API_TYPE ReadCancel
    {
    public:
        TL_IO_API explicit ReadCancel(const std::atomic<bool>&);
        TL_IO_API ~ReadCancel();

        ReadCancel(const ReadCancel&) = delete;
        ReadCancel& operator = (const ReadCancel&) = delete;

        //! Whether what this thread is reading is no longer wanted.
        TL_IO_API static bool isCancelled();

    private:
        const std::atomic<bool>* _previous = nullptr;
    };
}
