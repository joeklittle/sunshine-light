# The test program uses the same object files as sunshine.exe, only main.cpp is replaced
add_executable(bench EXCLUDE_FROM_ALL
        "${CMAKE_CURRENT_LIST_DIR}/bench.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/exact.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/hooks.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/film.cpp"
        "$<FILTER:$<TARGET_OBJECTS:sunshine>,EXCLUDE,/main\\.cpp>"
        $<TARGET_OBJECTS:nvenc_sdk_1100>
        $<TARGET_OBJECTS:nvenc_sdk_1200>
        $<TARGET_OBJECTS:nvenc_sdk_1300>
        $<TARGET_OBJECTS:nvenc_sdk_1301>)
target_include_directories(bench PRIVATE "${CMAKE_SOURCE_DIR}")
target_link_libraries(bench ${SUNSHINE_EXTERNAL_LIBRARIES} ${EXTRA_LIBS} pdh)
target_compile_definitions(bench PRIVATE ${SUNSHINE_DEFINITIONS})
target_compile_options(bench PRIVATE ${SUNSHINE_COMPILE_OPTIONS})
target_link_options(bench PRIVATE ${SUNSHINE_LINK_OPTIONS}
        "-Wl,--wrap=_ZN5platf4dxgi13duplication_t4initEPNS0_14display_base_tERKN5video8config_tE"
        "-Wl,--wrap=_ZN5platf4dxgi19amf_split_encoder_t6createEP12ID3D11DeviceRK14AVCodecContext"
        "-Wl,--wrap=_ZN5platf4dxgi19amf_split_encoder_t6encodeERKSt5arrayIP15ID3D11Texture2DLy2EERK7AVFrameRbRSt6vectorIhSaIhEE")
set_target_properties(bench PROPERTIES LINK_SEARCH_START_STATIC 1)
