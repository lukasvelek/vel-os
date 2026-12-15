# qttest (M41): a Qt Widgets program for make test, built with Qt's CMake files as a port that uses Qt would be
cmake_minimum_required(VERSION 3.21)
project(qttest LANGUAGES CXX)
find_package(Qt6 REQUIRED COMPONENTS Widgets)
qt_add_executable(qttest main.cpp)
target_link_libraries(qttest PRIVATE Qt6::Widgets)
