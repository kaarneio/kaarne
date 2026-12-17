// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once
#include <Threadix/Core/Core.h>
#include <Threadix/Core/enums/Types.h>

//------ Standard -------->

#include <thread>
#include <atomic>
#include <string>
#include <functional>


namespace Threadix {
    class BaseThread {
        //------------ Ctor, Dtor etc ---------------->
    public:
        BaseThread(std::string name, EThreadType type) : m_name(std::move(name)), m_thread_type(type) {};
        virtual ~BaseThread() = default;
        virtual void work_on(std::function<void(BaseThread *)> fn) {
            d_func = std::move(fn);
            m_working = true;
        };

        virtual void work() {};

        void terminate()                        { m_working = false; }; //exists so can control how many threads are active at a time.

        bool is_active()                        { return m_working; };
        std::thread::id get_internal_id()       { return d_id; };
        ETaskType get_task_type()             { return m_task_type; };
        EThreadType get_type()                { return m_thread_type; };

        std::string m_name;
    protected:

        ETaskType m_task_type = ETaskType::Main;
        EThreadType m_thread_type;

        std::atomic<bool> m_working = false;
        std::thread::id d_id;
        std::function<void(BaseThread *)> d_func;
    };

    class Thread : public BaseThread {
        //------------ Ctor, Dtor etc ---------------->
    public:

        //TODO set thread name into debugger on creation...
        //not easy to do.

        Thread(std::string name) : BaseThread(std::move(name), EThreadType::Async) {};
        virtual ~Thread() = default;

        virtual void work() final {};
        virtual void work_on(std::function<void(BaseThread *)> fn) override;

    private:

        std::jthread m_thread;

    };

    class FakeThread : public BaseThread {
    public:
        FakeThread(std::string name) : BaseThread(std::move(name), EThreadType::NonAsync) {};
        virtual ~FakeThread() = default;

        void work_on(std::function<void(BaseThread *)> fn) override;
        void work() override;

    };
}
