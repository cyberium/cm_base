# cm_base

What the CMaNGOS programs have in common, so that it is written once. C++20 (GCC 12 is enough), MIT.

| Part | Target | What |
|---|---|---|
| `log` | `cm::log` | the log of a server: a coloured screen, files that rotate, other destinations; who writes a line never waits. And its console: a line to type commands, always under the log |
| `paths` | `cm::paths` | where the files of a program are, whatever folder it is started from |

Each part is a library of its own. A program takes the ones it wants:

    set(CM_BASE_PARTS log)
    FetchContent_Declare(cm_base ...)
    FetchContent_MakeAvailable(cm_base)
    target_link_libraries(server PRIVATE cm::log)

`log` uses [spdlog](https://github.com/gabime/spdlog), downloaded when CMake runs, or that of the system with
`-DSYSTEM_SPDLOG=ON`. How to use it: `lib/log/include/cm/log/Log.h`.

## Changing it from a core

The cores download cm_base in their build folder: never change it there, it is lost with that folder. Clone it beside them
instead, and configure again (Visual Studio: "Delete Cache and Reconfigure"):

    projects/
      cm_base/          <- git clone
      mangos-classic/
      mangos-tbc/
      mangos-wotlk/

The cores then use this folder without any option, all three the same, and say so at the end of their configuration. Its
targets are in the solution of the servers. `-DUSE_LOCAL_CM_BASE=OFF` goes back to the version the core asks for: to try
before a push.

## Building it alone

    cmake --preset release            # or debug-asan, tsan
    cmake --build build/release
    ctest --preset release

The tests need the headers of Boost (1.83 or newer).
