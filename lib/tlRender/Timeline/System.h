// SPDX-License-Identifier: BSD-3-Clause
// Copyright Contributors to the tlRender project.

#pragma once

#include <tlRender/Timeline/Export.h>
#include <tlRender/IO/Read.h>
#include <tlRender/IO/Write.h>

#include <ftk/Core/ISystem.h>

#include <functional>

namespace tl
{
    class Player;

    //! Timeline system.
    class TL_TIMELINE_API_TYPE System : public ftk::ISystem
    {
        FTK_NON_COPYABLE(System);

    protected:
        System(const std::shared_ptr<ftk::Context>&);

    public:
        TL_TIMELINE_API virtual ~System();

        //! Create a new system.
        TL_TIMELINE_API static std::shared_ptr<System> create(const std::shared_ptr<ftk::Context>&);

        //! Let go of something on a thread of its own: what takes long to
        //! free and nobody waits for, such as the frames and the reader of a
        //! file that was closed. The function is called right away once the
        //! system is shut down, which waits for the ones before it.
        TL_TIMELINE_API void release(std::function<void()>);

        TL_TIMELINE_API void shutdown() override;
        TL_TIMELINE_API void tick() override;
        TL_TIMELINE_API std::chrono::milliseconds getTickTime() const override;

        //! Busy while a player is playing, so that the application's loop
        //! notices each frame on time.
        TL_TIMELINE_API bool isBusy() const override;

    private:
        void _addPlayer(const std::shared_ptr<Player>&);

        friend class Player;

        FTK_PRIVATE();
    };
}
