cmake_minimum_required(VERSION 3.16)
project(GpuMaintenanceTool VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
find_package(Qt5 5.12 REQUIRED COMPONENTS Widgets Test)

# GUI 仅认可与本次构建对应的安装脚本。
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/install.sh")
file(SHA256 "${CMAKE_CURRENT_SOURCE_DIR}/install.sh" GPU_INSTALL_SCRIPT_SHA256)

set(driver_gui_sources
    src/platform/SystemInfo.h
    src/backend/driver/DriverBackend.h src/backend/driver/DriverBackend.cpp src/backend/driver/preflight.qrc
    src/core/DriverController.h src/core/DriverController.cpp
    src/ui/MainWindow.h src/ui/MainWindow.cpp
    src/ui/LogView.h src/ui/LogView.cpp)
add_library(driver-gui-core STATIC ${driver_gui_sources})
target_include_directories(driver-gui-core PUBLIC src)
target_link_libraries(driver-gui-core PUBLIC Qt5::Widgets)
target_compile_definitions(driver-gui-core PUBLIC GPU_VERSION="${PROJECT_VERSION}" $<$<CONFIG:Debug>:GPU_DEVELOPMENT> PRIVATE GPU_INSTALL_SCRIPT_SHA256="${GPU_INSTALL_SCRIPT_SHA256}")

add_executable(gpu-maintenance-tool src/main.cpp)
target_link_libraries(gpu-maintenance-tool PRIVATE driver-gui-core)

enable_testing()
# Fixture injection is compiled only into the separate test library, never the product.
add_library(driver-gui-test-core STATIC ${driver_gui_sources})
target_include_directories(driver-gui-test-core PUBLIC src)
target_link_libraries(driver-gui-test-core PUBLIC Qt5::Widgets)
target_compile_definitions(driver-gui-test-core PUBLIC GPU_VERSION="${PROJECT_VERSION}" GPU_DEVELOPMENT GPU_TESTING PRIVATE PREFLIGHT_STUB="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/preflight_stub.py" GPU_INSTALL_SCRIPT_SHA256="${GPU_INSTALL_SCRIPT_SHA256}")
add_executable(test_gui tests/test_gui.cpp)
target_link_libraries(test_gui PRIVATE driver-gui-test-core Qt5::Test)
add_dependencies(test_gui gpu-maintenance-tool)
add_test(NAME phase1-gui COMMAND test_gui)
set_tests_properties(phase1-gui PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 30 LABELS phase1-fast)

add_executable(test_system tests/test_system.cpp)
target_link_libraries(test_system PRIVATE driver-gui-core Qt5::Test)
add_test(NAME phase1-system COMMAND test_system)
set_tests_properties(phase1-system PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 30 LABELS phase1-fast)

add_executable(phase1-query-stub tests/fixtures/query_stub.cpp)
add_executable(test_backend tests/test_backend.cpp)
target_link_libraries(test_backend PRIVATE driver-gui-test-core Qt5::Test)
add_dependencies(test_backend phase1-query-stub)
target_compile_definitions(test_backend PRIVATE QUERY_STUB="$<TARGET_FILE:phase1-query-stub>")
add_test(NAME phase1-backend COMMAND test_backend)
set_tests_properties(phase1-backend PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 30 LABELS phase1-fast)

add_executable(test_log tests/test_log.cpp)
target_link_libraries(test_log PRIVATE driver-gui-test-core Qt5::Test)
add_dependencies(test_log phase1-query-stub)
target_compile_definitions(test_log PRIVATE QUERY_STUB="$<TARGET_FILE:phase1-query-stub>")
add_test(NAME phase1-log COMMAND test_log)
set_tests_properties(phase1-log PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 45 LABELS phase1-log)

# Phase02 test-only fixtures; native CTest execution, no product fixture injection.
add_test(NAME phase2-archive COMMAND /usr/bin/python3 -I -B ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_preflight_archive.py -v)
set_tests_properties(phase2-archive PROPERTIES TIMEOUT 30 LABELS phase2-fast)
add_executable(test_preflight_backend tests/test_preflight_backend.cpp)
target_link_libraries(test_preflight_backend PRIVATE driver-gui-test-core Qt5::Test)
add_dependencies(test_preflight_backend gpu-maintenance-tool phase1-query-stub)
target_compile_definitions(test_preflight_backend PRIVATE QUERY_STUB="$<TARGET_FILE:phase1-query-stub>")
# Includes the real asynchronous integration path in both modes.
add_test(NAME phase2-backend COMMAND test_preflight_backend)
set_tests_properties(phase2-backend PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 180 LABELS phase2-fast)

add_test(NAME phase2-plan COMMAND /usr/bin/python3 -I -B ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_preflight_plan.py -v)
set_tests_properties(phase2-plan PROPERTIES TIMEOUT 30 LABELS phase2-fast)

# Isolate each suite's writable fixtures from the build and other test roots.
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/phase2-archive-fixtures" "${CMAKE_CURRENT_BINARY_DIR}/phase2-backend-fixtures" "${CMAKE_CURRENT_BINARY_DIR}/phase2-plan-fixtures")
set_tests_properties(phase2-plan PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/phase2-plan-fixtures")
set_tests_properties(phase2-archive PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/phase2-archive-fixtures")
set_tests_properties(phase2-backend PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/phase2-backend-fixtures")
