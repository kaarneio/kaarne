# Threadix (vendored, trimmed)

A small threading library, vendored in trimmed form under
`Dependencies/Threadix`. Not fetched via CPM like the other Kaarne
dependencies; it is vendored directly.

## What's here, and what's deliberately not

Only the plain-OS-thread subset:

```
src/Threadix/Core/Core.h            typedefs, Ref/Unique/make_ref
src/Threadix/Core/enums/Types.h     Task, ETaskType, EThreadType, ...
src/Threadix/Core/Error.h           TaskError, CancelledTask, run_guarded()
src/Threadix/Core/Structures/Specs.h TaskWorkerSpecs
src/Threadix/Core/Fence.h/.cpp      GPU-fence-style completion counter
src/Threadix/Core/Thread.h/.cpp     BaseThread / Thread (std::jthread) / FakeThread
src/Threadix/Core/Threadpool.h/.cpp work-stealing thread pool
src/Threadix/Core/Future.h/.cpp     std::future<T> wrapper, exception-free .get()
```

**Not vendored:** `FiberPool`, `Worker`, `ThreadingModule`, `PhaseChain`,
`Cancel.h` (`CancelSource`), `Barrier`, `Semaphore`, `Event`, `Queues`,
`JobCounter`, the `Experimental/` demo app, and `External/minicoro.h`.

The reason is a single, verified fact about upstream Threadix's own
`CMakeLists.txt`: it applies MSVC's `/GT` (fiber-safe TLS) as a **PUBLIC**
compile option on the whole `Threadix` static library, unconditionally,
because `ThreadingModule` always creates fiber-capable workers and
`Threadpool`'s header code needs to be `/GT`-safe *if it might run on a
thread a fiber has borrowed*. Reading the actual source confirmed that
`Threadpool`/`Thread`/`Fence`/`Future` never reference fibers or
`minicoro.h` at all — only `FiberPool.cpp`, `Worker.h/.cpp`, and
`ThreadingModule.h/.cpp` do. A bare `Threadpool`, used directly (not through
`Worker`/`ThreadingModule`), never runs on a fiber-borrowed thread, so it
never needs `/GT`. This subset builds without it.

One line was edited from upstream: `Thread.cpp` had an unused
`#include <Threadix/Threadix.h>` (the umbrella header, which pulls in
everything above) — removed, since nothing in the file used it and keeping
it would have defeated the whole point of this trim.

## Usage in Kaarne

Construct `Threadix::Threadpool` directly with a `Threadix::TaskWorkerSpecs`
— not through `Threadix::async()`/`parallel_for()` (those live in the
umbrella header and require `ThreadingModule::get()`, a process-wide
singleton this project doesn't create). `Threadpool::enqueue()` takes a
`Threadix::Task` (`std::move_only_function<void()>`); pair it with a
`std::promise<T>`/`std::future<T>` (or `Threadix::Future<T>`, which wraps
one) to get a result back.

Gated behind the `KAARNE_ENABLE_THREADING` CMake option (default `ON`) — see
the root `CMakeLists.txt`.

## Syncing from upstream

If upstream Threadix changes any of the eight files above, re-copy them from
a local checkout (e.g. `C:\Projects\MyProject\Dependencies\Threadix\Threadix\src\Threadix\`)
and re-apply the `Thread.cpp` include removal. There is no automated sync —
this is a deliberate, hand-maintained subset, not a submodule.
