// SPDX-License-Identifier: BSD-3-Clause
// Copyright Contributors to the tlRender project.

#include <tlRender/IO/ReadCancel.h>

namespace tl
{
    namespace
    {
        thread_local const std::atomic<bool>* current = nullptr;
    }

    ReadCancel::ReadCancel(const std::atomic<bool>& value) :
        _previous(current)
    {
        current = &value;
    }

    ReadCancel::~ReadCancel()
    {
        current = _previous;
    }

    bool ReadCancel::isCancelled()
    {
        return current && *current;
    }
}
