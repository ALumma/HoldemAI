cmake_minimum_required(VERSION 3.20)
project(HoldemAI VERSION 0.1.0 LANGUAGES CXX)

set(HOLDEMAI_WARNINGS)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    set(HOLDEMAI_WARNINGS -Wall -Wextra -Wpedantic)
endif()

add_library(holdem_engine
    src/types.cpp
    src/tournament.cpp
    src/training.cpp
    src/holdem_engine.cpp
    src/standard_evaluator.cpp
    src/phh_history.cpp
    src/game_runner.cpp)
target_include_directories(holdem_engine PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(holdem_engine PUBLIC cxx_std_20)
target_compile_options(holdem_engine PRIVATE ${HOLDEMAI_WARNINGS})

add_executable(engine_outline examples/engine_outline.cpp)
target_link_libraries(engine_outline PRIVATE holdem_engine)
target_compile_options(engine_outline PRIVATE ${HOLDEMAI_WARNINGS})

include(CTest)
if(BUILD_TESTING)
    add_executable(engine_tests tests/engine_tests.cpp)
    target_link_libraries(engine_tests PRIVATE holdem_engine)
    target_compile_options(engine_tests PRIVATE ${HOLDEMAI_WARNINGS})
    add_test(NAME engine_tests COMMAND engine_tests)

    add_executable(hand_engine_tests tests/hand_engine_tests.cpp)
    target_link_libraries(hand_engine_tests PRIVATE holdem_engine)
    target_compile_options(hand_engine_tests PRIVATE ${HOLDEMAI_WARNINGS})
    add_test(NAME hand_engine_tests COMMAND hand_engine_tests)

    add_executable(history_tests tests/history_tests.cpp)
    target_link_libraries(history_tests PRIVATE holdem_engine)
    target_compile_options(history_tests PRIVATE ${HOLDEMAI_WARNINGS})
    add_test(NAME history_tests COMMAND history_tests)

    add_executable(game_runner_tests tests/game_runner_tests.cpp)
    target_link_libraries(game_runner_tests PRIVATE holdem_engine)
    target_compile_options(game_runner_tests PRIVATE ${HOLDEMAI_WARNINGS})
    add_test(NAME game_runner_tests COMMAND game_runner_tests)
endif()
