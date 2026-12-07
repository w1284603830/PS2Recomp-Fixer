option(PS2X_ENABLE_AVX2 "Allow static /arch:AVX2 codegen in ReleaseMode (breaks pre-AVX2 CPUs)" OFF)

include(CheckIPOSupported)

check_ipo_supported(RESULT IPO_SUPPORTED OUTPUT IPO_ERROR)

function(EnableFastReleaseMode TargetName)
    # [Fixer] Default builds must run on SSE4.1 Xeons. Static AVX2 requires an explicit opt-in.
    if(MSVC AND PS2X_ENABLE_AVX2)
        target_compile_options(${TargetName} PRIVATE $<$<CONFIG:Release>:/arch:AVX2>)
    endif()

    # Preserve the existing single-config fast-math and inlining policy.
    if(CMAKE_CONFIGURATION_TYPES OR NOT CMAKE_BUILD_TYPE STREQUAL "Release")
        return()
    endif()
    message("> Enabling optimization for: ${TargetName}")
    if(MSVC)
        target_compile_options(${TargetName} PRIVATE
            $<$<CONFIG:Release>:
                /Oi # intrinsics
                /Gy # function-level linking
                /Gw # global data in COMDAT
                /GF # string pooling
                /Zc:inline # remove unreferenced inline
                /fp:fast # fast math (graphics friendly)
                /GS- # Disable Buffer Security Check (faster)
                /Qspectre- # Disable Spectre mitigations (faster)
            >
        )

        target_link_options(${TargetName} PRIVATE
            $<$<CONFIG:Release>:
                /OPT:REF # remove unreferenced
                /OPT:ICF # fold identical COMDATs
            >
        )
    endif()

    # The runtime project owns IPO for its library and the runner's link-only /LTCG.
    if(ARGV1 STREQUAL "NO_IPO")
        return()
    endif()
    if(IPO_SUPPORTED)
        set_property(TARGET ${TargetName} PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
    else()
        message(WARNING "Interprocedural optimization not supported: ${IPO_ERROR}")
    endif()
endfunction()