cmake_minimum_required(VERSION 3.21)
project(desktop-prompt LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Qt6 REQUIRED COMPONENTS Gui Quick QuickControls2)
get_filename_component(ICON_DIR ${ICON} DIRECTORY)
set(UI ${CMAKE_CURRENT_SOURCE_DIR}/../../../ui)

qt_add_executable(desktop-prompt main.cpp)
qt_add_resources(desktop-prompt prompt PREFIX / FILES Prompt.qml)
qt_add_resources(desktop-prompt icon PREFIX / BASE ${ICON_DIR} FILES ${ICON})
qt_add_resources(desktop-prompt fonts PREFIX / BASE ${UI} FILES
    ${UI}/fonts/Inter-Regular.ttf ${UI}/fonts/Inter-SemiBold.ttf)
target_link_libraries(desktop-prompt PRIVATE Qt6::Gui Qt6::Quick Qt6::QuickControls2)
