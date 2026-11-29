# Integration tests for subtitle text-layer pixel compositing.
#
# These are standalone programs that exercise the public SDL3_ttf and SDL3
# surface APIs.  They are only built when SDLTTF_TESTS is enabled and are
# registered with CTest.  The test fonts come from the harfbuzz submodule
# vendored under external/; the binaries fall back to skipping test cases
# when the files are absent, and the paths can be overridden at runtime via
# the SDLTTF_TEST_MONO_FONT / SDLTTF_TEST_COLOR_FONT environment variables.

if(SDLTTF_TESTS)
    set(SDLTTF_TEST_MONO_FONT
        "${CMAKE_SOURCE_DIR}/external/harfbuzz/perf/fonts/Roboto-Regular.ttf"
        CACHE FILEPATH "Monochrome font used by the text-layer tests")
    set(SDLTTF_TEST_COLOR_FONT
        "${CMAKE_SOURCE_DIR}/external/harfbuzz/test/api/fonts/NotoColorEmoji.subset.default.39.ttf"
        CACHE FILEPATH "Color bitmap font used by the text-layer tests")

    add_executable(testtextlayer testtextlayer.c)
    target_link_libraries(testtextlayer PRIVATE
        SDL3_ttf::${sdl3_ttf_target_name}
        ${sdl3_target_name})
    target_compile_definitions(testtextlayer PRIVATE
        "SDLTTF_TEST_MONO_FONT=\"${SDLTTF_TEST_MONO_FONT}\""
        "SDLTTF_TEST_COLOR_FONT=\"${SDLTTF_TEST_COLOR_FONT}\"")
    if("c_std_99" IN_LIST CMAKE_C_COMPILE_FEATURES)
        target_compile_features(testtextlayer PRIVATE c_std_99)
    endif()
    sdl_add_warning_options(testtextlayer WARNING_AS_ERROR ${SDLTTF_WERROR})
    sdl_target_link_options_no_undefined(testtextlayer)

    add_test(NAME testtextlayer COMMAND testtextlayer)
endif()
