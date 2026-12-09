cmake_minimum_required(VERSION 3.22.1)
project(veb_comand_recovery_android LANGUAGES CXX)

get_filename_component(
    REPOSITORY_ROOT
    "${CMAKE_CURRENT_LIST_DIR}/../../../../.."
    ABSOLUTE
)

add_library(
    recovery
    SHARED
    "${REPOSITORY_ROOT}/src/import/WavRecovery.cpp"
    native-lib.cpp
)

target_include_directories(recovery PRIVATE "${REPOSITORY_ROOT}/src")
target_compile_definitions(recovery PRIVATE WAV_RECOVERY_NO_LIBARCHIVE)
target_compile_features(recovery PRIVATE cxx_std_17)
