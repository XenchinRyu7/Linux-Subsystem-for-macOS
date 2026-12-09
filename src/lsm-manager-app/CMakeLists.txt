# LSM Manager desktop app (Qt Widgets + WebEngine). Built only when Qt6 is
# available; otherwise the CLI launcher remains and reports the missing app.
find_package(Qt6 COMPONENTS Widgets WebEngineWidgets Network QUIET)
if(Qt6_FOUND)
    set(CMAKE_AUTOMOC ON)
    add_executable(LsmManagerApp main.cpp)
    set_target_properties(LsmManagerApp PROPERTIES OUTPUT_NAME LsmManager)
    target_link_libraries(LsmManagerApp PRIVATE Qt6::Widgets Qt6::WebEngineWidgets Qt6::Network)
    set(LSM_MANAGER_APP_BUILT ON PARENT_SCOPE)
else()
    set(LSM_MANAGER_APP_BUILT OFF PARENT_SCOPE)
    if(LSM_REQUIRE_MANAGER)
        message(FATAL_ERROR
            "Qt6 Widgets/WebEngine not found, so the LsmManager desktop app "
            "cannot be built. Install Qt6 (Arch: qt6-base qt6-webengine; "
            "Fedora: qt6-qtbase-devel qt6-qtwebengine-devel; "
            "Debian/Ubuntu: qt6-base-dev libqt6webenginewidgets6-dev) and "
            "re-run, or configure with -DLSM_REQUIRE_MANAGER=OFF for an "
            "explicit CLI-only build without the Manager.")
    endif()
    message(WARNING
        "Qt6 Widgets/WebEngine not found: LsmManager desktop app NOT built "
        "(CLI-only build; this is only expected with LSM_REQUIRE_MANAGER=OFF)")
endif()
