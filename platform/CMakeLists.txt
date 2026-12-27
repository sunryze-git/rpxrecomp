cmake_minimum_required(VERSION 3.21)
project(rpx_platform LANGUAGES CXX)

find_package(Qt6 REQUIRED COMPONENTS Core Network)
set(CMAKE_AUTOMOC ON)
add_library(rpx_platform STATIC titlecatalog.cpp nandstore.cpp modstore.cpp cemurules.cpp modcatalog.cpp consolestore.cpp shadercache.cpp)
target_compile_features(rpx_platform PUBLIC cxx_std_20)
target_include_directories(rpx_platform PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(rpx_platform PUBLIC Qt6::Core Qt6::Network)

# Static archives supply these objects only to clients that do not already link the runtime.
if(NOT WIN32)
    target_sources(rpx_platform PRIVATE ../runtime/mods.cpp ../runtime/ucdb.cpp ../runtime/platform_posix.cpp)
    target_link_libraries(rpx_platform PRIVATE ${CMAKE_DL_LIBS} pthread)
    add_executable(rpx-services cli.cpp)
    target_link_libraries(rpx-services PRIVATE rpx_platform)
    set_target_properties(rpx-services PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/..")
endif()
