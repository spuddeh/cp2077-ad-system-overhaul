cmake_minimum_required(VERSION 3.21)
project(AdSystemOverhaul LANGUAGES CXX)

include(red4ext-plugin.cmake)

add_library(AdSystemOverhaul SHARED src/Main.cpp)
red4ext_plugin(AdSystemOverhaul)
