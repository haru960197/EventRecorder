cmake_minimum_required(VERSION 3.5)

project(event_recorder)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Threads REQUIRED)
find_package(MetavisionHAL REQUIRED)
find_package(MetavisionSDK COMPONENTS base REQUIRED)

add_executable(event_recorder main.cpp recording_config.hpp)
target_link_libraries(event_recorder
    Metavision::HAL
    Metavision::HAL_discovery
    MetavisionSDK::base
    Threads::Threads
)
