cmake_minimum_required(VERSION 3.21)
project(cafe_ui LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)

find_package(Qt6 REQUIRED COMPONENTS Gui Quick QuickControls2)
find_package(Vulkan REQUIRED)

set_source_files_properties(Theme.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)

qt_add_library(cafe_ui SHARED cafe_ui.cpp guestview.cpp session.cpp)
qt_add_qml_module(cafe_ui
    URI Cafe.Ui
    VERSION 1.0
    NO_PLUGIN
    QML_FILES
        Main.qml Shell.qml Library.qml Nand.qml Settings.qml Logs.qml Glass.qml FocusRing.qml CafeScrollBar.qml
        Theme.qml CafeButton.qml CafeSwitch.qml CafeSlider.qml Segmented.qml SettingRow.qml
    RESOURCES noise.png
    SOURCES guestview.h session.h)
target_link_libraries(cafe_ui PRIVATE Qt6::Gui Qt6::Quick Qt6::QuickControls2 Vulkan::Vulkan)
set(CAFE_UI_OUTPUT_DIR ${CMAKE_BINARY_DIR} CACHE PATH "Where libcafe_ui.so goes")
set_target_properties(cafe_ui PROPERTIES LIBRARY_OUTPUT_DIRECTORY ${CAFE_UI_OUTPUT_DIR})
