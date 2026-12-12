add_executable(tether_cli
    main.cpp
    bt_commands.cpp
    daemon_io.cpp
    install_commands.cpp
    native_host.cpp
    network_commands.cpp
    options.cpp
    output.cpp
    share_commands.cpp
    verbs.cpp
)

target_link_libraries(tether_cli PRIVATE tether)

# Output into root build dir instead of nested build/src/cli
set_target_properties(tether_cli PROPERTIES 
    OUTPUT_NAME tether
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
)

install(TARGETS tether_cli
        RUNTIME DESTINATION bin)

