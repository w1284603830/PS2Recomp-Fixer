# [Fixer] Windows release route with clang-cl and lld-link (docs/PGO.md in PS2Recomp-Fixer).
#
# - The SSE4.1 baseline flag that clang needs: MSVC accepts SSE4.1 intrinsics without /arch, clang only when the
#   target feature is on. SSE4.1 is already the runtime's CPU baseline (ps2_host_cpu refuses older CPUs).
# - PS2X_PGO: profile-guided optimisation. GENERATE builds the instrumented training build, USE builds with a merged
#   .profdata. The profile has to come from running the game, so each port trains its own (tools/pgo/pgo_train.py).
# - PS2X_LTO: ThinLTO. "runtime" covers ps2_runtime only (the scheduler / memory / timer helpers that call each other
#   on every guest block); "all" also covers the generated code, with much longer links.
#
# MSVC builds are unaffected. PS2X_PGO and PS2X_LTO need clang-cl; for MSVC, PS2X_RUNTIME_LTCG stays the LTCG switch.

set(PS2X_CLANG_CL OFF)
if(MSVC AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    set(PS2X_CLANG_CL ON)
endif()

set(PS2X_PGO "OFF" CACHE STRING "clang-cl profile-guided optimisation: OFF, GENERATE (instrumented training build) or USE")
set_property(CACHE PS2X_PGO PROPERTY STRINGS OFF GENERATE USE)
set(PS2X_PGO_PROFILE "" CACHE FILEPATH "Merged .profdata for PS2X_PGO=USE")
set(PS2X_LTO "OFF" CACHE STRING "clang-cl ThinLTO: OFF, runtime (ps2_runtime only) or all (every target)")
set_property(CACHE PS2X_LTO PROPERTY STRINGS OFF runtime all)
set(PS2X_LTO_JOBS "" CACHE STRING "lld-link ThinLTO backend jobs (empty: the number of logical cores)")

string(TOUPPER "${PS2X_PGO}" PS2X_PGO_MODE)
string(TOLOWER "${PS2X_LTO}" PS2X_LTO_MODE)
if(NOT PS2X_PGO_MODE MATCHES "^(OFF|GENERATE|USE)$")
    message(FATAL_ERROR "PS2X_PGO must be OFF, GENERATE or USE (got '${PS2X_PGO}')")
endif()
if(NOT PS2X_LTO_MODE MATCHES "^(off|runtime|all)$")
    message(FATAL_ERROR "PS2X_LTO must be OFF, runtime or all (got '${PS2X_LTO}')")
endif()
if((NOT PS2X_PGO_MODE STREQUAL "OFF" OR NOT PS2X_LTO_MODE STREQUAL "off") AND NOT PS2X_CLANG_CL)
    message(FATAL_ERROR "PS2X_PGO and PS2X_LTO need clang-cl with lld-link (CMAKE_CXX_COMPILER=clang-cl.exe, "
                        "CMAKE_LINKER=lld-link.exe). MSVC builds use PS2X_RUNTIME_LTCG for link-time code generation.")
endif()

if(PS2X_CLANG_CL AND NOT PS2X_IS_ARM_TARGET)
    add_compile_options(-msse4.1)
endif()

if(PS2X_PGO_MODE STREQUAL "GENERATE")
    add_compile_options(-fprofile-instr-generate)
    # clang-cl does not define __LLVM_INSTR_PROFILE_GENERATE; ps2_pgo.cpp keys off this macro instead.
    add_compile_definitions(PS2X_PGO_GENERATE=1)
    # CMake links clang-cl targets with lld-link directly, so the profile runtime is named here.
    execute_process(COMMAND "${CMAKE_CXX_COMPILER}" /clang:-print-resource-dir
                    OUTPUT_VARIABLE _ps2x_clang_resource_dir OUTPUT_STRIP_TRAILING_WHITESPACE
                    RESULT_VARIABLE _ps2x_clang_rc)
    file(TO_CMAKE_PATH "${_ps2x_clang_resource_dir}" _ps2x_clang_resource_dir)
    set(PS2X_PGO_RUNTIME_LIB "${_ps2x_clang_resource_dir}/lib/windows/clang_rt.profile-x86_64.lib")
    if(NOT _ps2x_clang_rc EQUAL 0 OR NOT EXISTS "${PS2X_PGO_RUNTIME_LIB}")
        message(FATAL_ERROR "PS2X_PGO=GENERATE: clang_rt.profile-x86_64.lib not found under '${_ps2x_clang_resource_dir}'. "
                            "Use the official LLVM Windows package, which ships the profile runtime.")
    endif()
    add_link_options("${PS2X_PGO_RUNTIME_LIB}")
    message(STATUS "PGO: instrumented build (profile runtime ${PS2X_PGO_RUNTIME_LIB})")
elseif(PS2X_PGO_MODE STREQUAL "USE")
    if(NOT EXISTS "${PS2X_PGO_PROFILE}")
        message(FATAL_ERROR "PS2X_PGO=USE needs PS2X_PGO_PROFILE=<merged .profdata> (got '${PS2X_PGO_PROFILE}')")
    endif()
    file(TO_CMAKE_PATH "${PS2X_PGO_PROFILE}" _ps2x_profile)
    # The two profile diagnostics stay on even after -Wno-everything in CMAKE_<LANG>_FLAGS (these options come later
    # on the command line). `pgo_train.py check` counts them in the build log: functions whose source changed since
    # training get no profile, and nothing else would say so. Ninja does not rebuild when only the profile's contents
    # change: use a new file name per training (build_all.ps1 passes a copy named after the content hash).
    add_compile_options("-fprofile-instr-use=${_ps2x_profile}" -Wprofile-instr-out-of-date -Wprofile-instr-unprofiled)
    message(STATUS "PGO: optimising with ${_ps2x_profile}")
endif()

if(NOT PS2X_LTO_MODE STREQUAL "off")
    if(PS2X_LTO_MODE STREQUAL "all")
        add_compile_options(-flto=thin)
    endif() # "runtime": ps2xRuntime/CMakeLists.txt adds -flto=thin to ps2_runtime only
    set(_ps2x_lto_jobs "${PS2X_LTO_JOBS}")
    if(_ps2x_lto_jobs STREQUAL "")
        cmake_host_system_information(RESULT _ps2x_lto_jobs QUERY NUMBER_OF_LOGICAL_CORES)
    endif()
    # The cache lets an incremental link reuse the ThinLTO backend output of unchanged modules.
    add_link_options("/opt:lldltojobs=${_ps2x_lto_jobs}" "/lldltocache:${CMAKE_BINARY_DIR}/lto-cache")
    message(STATUS "ThinLTO: ${PS2X_LTO_MODE} (${_ps2x_lto_jobs} backend jobs)")
endif()
