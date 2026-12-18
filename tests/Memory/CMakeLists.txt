cmake_minimum_required(VERSION 3.21)
project(ORGMemoryTests LANGUAGES CXX)
enable_testing()

# The video memory target's shares and hysteresis (CPU only: its source alone, without BasicRHI or OpenRenderGraph).
set(_memory_root "${CMAKE_CURRENT_LIST_DIR}/../..")
add_executable(ORGBudgetTargetTests BudgetTargetTests.cpp "${_memory_root}/src/Memory/BudgetTarget.cpp")
target_compile_features(ORGBudgetTargetTests PRIVATE cxx_std_20)
target_include_directories(ORGBudgetTargetTests PRIVATE "${_memory_root}/include")
target_compile_options(ORGBudgetTargetTests PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
add_test(NAME ORGBudgetTargetTests COMMAND ORGBudgetTargetTests)
