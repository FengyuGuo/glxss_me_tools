cmake_minimum_required(VERSION 3.10)
project(glxss_lcd CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBUSB REQUIRED libusb-1.0)

link_directories(${LIBUSB_LIBRARY_DIRS})

add_executable(glxss_lcd main.cpp)
target_include_directories(glxss_lcd PRIVATE ${LIBUSB_INCLUDE_DIRS})
target_link_libraries(glxss_lcd PRIVATE ${LIBUSB_LIBRARIES})
