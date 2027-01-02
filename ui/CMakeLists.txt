cmake_minimum_required(VERSION 3.21)
project(cafe LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)

find_package(Qt6 REQUIRED COMPONENTS Gui Network Quick QuickControls2)
find_package(Vulkan REQUIRED)

set_source_files_properties(Theme.qml GameOptionList.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)

qt_policy(SET QTP0001 NEW)

find_package(PkgConfig REQUIRED)
separate_arguments(CAFE_PACKAGES UNIX_COMMAND "${CAFE_PACKAGES}")
pkg_check_modules(Runtime REQUIRED IMPORTED_TARGET ${CAFE_PACKAGES})
separate_arguments(CAFE_OBJECTS UNIX_COMMAND "${CAFE_OBJECTS}")
add_compile_options(-Wall)
add_subdirectory(../platform platform)
qt_add_executable(cafe ${CAFE_OBJECTS} cafe_ui.cpp guestview.cpp mousecapture.cpp session.cpp crashreport.cpp discord.cpp titles.cpp preferences.cpp controllers.cpp logs.cpp stores.cpp)
qt_add_qml_module(cafe
    URI Cafe.Ui
    VERSION 1.0
    NO_PLUGIN
    OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/Cafe/Ui
    QML_FILES
        Main.qml GamePad.qml Shell.qml Library.qml Tasks.qml Mods.qml FindMods.qml Nand.qml ConsoleFiles.qml Settings.qml ScrollPage.qml Logs.qml Sidebar.qml GameSettings.qml GameOptions.qml GameUpdate.qml GameOptionList.qml PageHeader.qml Breadcrumb.qml FocusRing.qml CafeScrollBar.qml
        Theme.qml CafeButton.qml CafeDialog.qml QuestionDialog.qml DialogHeading.qml DialogButtons.qml BodyText.qml ControlLabel.qml Icon.qml NavItem.qml Notice.qml StatusCard.qml SessionBar.qml Tabs.qml TitleCover.qml CafeSwitch.qml CafeSlider.qml CafeTextField.qml Segmented.qml SettingRow.qml SettingGroup.qml SwitchRow.qml ChoiceRow.qml SliderRow.qml
        ValueSlider.qml NumberField.qml ResetRow.qml RestartRow.qml KeyBinder.qml ControllerBinder.qml ControllerSetup.qml DisplaySettings.qml GraphicsSettings.qml AudioSettings.qml
        ControlsSettings.qml PerformanceOverlay.qml CompilePopup.qml SetupGuide.qml DownloadProgress.qml
        AppearanceSettings.qml AccentPicker.qml ConsoleSettings.qml AdvancedSettings.qml Picker.qml
        ScreenPreview.qml ControllerPreview.qml
    SOURCES guestview.h mousecapture.h session.h titles.h preferences.h controllers.h logs.h stores.h latinkey.h screenawake.h)
qt_add_resources(cafe fonts PREFIX /fonts BASE fonts FILES
    fonts/Inter-Regular.ttf fonts/Inter-Medium.ttf fonts/Inter-SemiBold.ttf)
target_link_libraries(cafe PRIVATE rpx_platform PkgConfig::Runtime m pthread Qt6::Gui Qt6::Network Qt6::Quick Qt6::QuickControls2 Vulkan::Vulkan)

if(NOT WIN32)
    find_package(Qt6 REQUIRED COMPONENTS DBus)
    target_link_libraries(cafe PRIVATE Qt6::DBus)

    # Holding the pointer on Wayland takes two protocols that Qt does not offer.
    enable_language(C)
    pkg_check_modules(Wayland REQUIRED IMPORTED_TARGET wayland-client)
    find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)
    foreach(protocol pointer-constraints relative-pointer)
        set(xml ${CMAKE_CURRENT_SOURCE_DIR}/wayland/${protocol}-unstable-v1.xml)
        set(output ${CMAKE_CURRENT_BINARY_DIR}/${protocol})
        add_custom_command(OUTPUT ${output}.h ${output}.c DEPENDS ${xml}
            COMMAND ${WAYLAND_SCANNER} client-header ${xml} ${output}.h
            COMMAND ${WAYLAND_SCANNER} private-code ${xml} ${output}.c)
        target_sources(cafe PRIVATE ${output}.h ${output}.c)
    endforeach()
    target_include_directories(cafe PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
    set_source_files_properties(mousecapture.cpp PROPERTIES COMPILE_DEFINITIONS CAFE_WAYLAND)
    target_link_libraries(cafe PRIVATE PkgConfig::Wayland)
endif()

# Guest bundles resolve runtime calls against the executable.
set_target_properties(cafe PROPERTIES ENABLE_EXPORTS ON RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/..")
if(WIN32)
    # Bundles are DLLs, which resolve them when linked: against libcafe.dll.a, the import library of
    # everything cafe.exe exports.
    set_target_properties(cafe PROPERTIES ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/..")
    target_link_options(cafe PRIVATE -Wl,--export-all-symbols -static-libgcc -static-libstdc++)
    target_link_libraries(cafe PRIVATE ws2_32 iphlpapi)
endif()

# Nix installs Qt Quick modules outside qtbase's default import path.
if(DEFINED ENV{CAFE_QML_DIR})
    set_source_files_properties(cafe_ui.cpp PROPERTIES COMPILE_DEFINITIONS "CAFE_QML_DIR=\"$ENV{CAFE_QML_DIR}\"")
endif()
