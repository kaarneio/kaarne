// SPDX-License-Identifier: AGPL-3.0-or-later
#include <Threadix/Core/Core.h>

//------ Standard -------->

#include "Thread.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#endif

namespace {

    //Debugger-visible thread names. MUST run ON the thread being named — the old attempt
    //failed because it Async'd the call onto a worker that wasn't running yet.
    void set_current_thread_name(_UNUSED const std::string& name) {

#ifdef _WIN32
        const int wide_len = MultiByteToWideChar(CP_UTF8, 0, name.c_str(), -1, nullptr, 0);
        if (wide_len <= 0)
            return;

        std::wstring wide(static_cast<size_t>(wide_len), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, name.c_str(), -1, wide.data(), wide_len);
        SetThreadDescription(GetCurrentThread(), wide.c_str());
#endif
    }

}

namespace Threadix {


    //-------------- Thread -------------------->
    void Thread::work_on(std::function<void(BaseThread *)> fn) {
        BaseThread::work_on(std::move(fn));
        m_thread = std::jthread([this]() {
            set_current_thread_name(m_name);
            d_func(this);
        });
        d_id = m_thread.get_id();
    }

    //------------ Fake Thread ----------------->

    void FakeThread::work_on(std::function<void(BaseThread *)> fn) {
        BaseThread::work_on(fn);
        d_id = std::this_thread::get_id();
    }

    void FakeThread::work() {

        d_func(this);

    }

}
