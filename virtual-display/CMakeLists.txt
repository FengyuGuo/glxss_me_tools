cmake_minimum_required(VERSION 3.10)
project(glxss_mirror CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBUSB REQUIRED libusb-1.0)
pkg_check_modules(X11 REQUIRED x11 xext xcomposite)

link_directories(${LIBUSB_LIBRARY_DIRS} ${X11_LIBRARY_DIRS})

add_executable(glxss_mirror mirror.cpp)
target_include_directories(glxss_mirror PRIVATE ${LIBUSB_INCLUDE_DIRS} ${X11_INCLUDE_DIRS})
target_link_libraries(glxss_mirror PRIVATE ${LIBUSB_LIBRARIES} ${X11_LIBRARIES})
