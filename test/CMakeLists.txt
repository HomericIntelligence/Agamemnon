cmake_minimum_required(VERSION 3.20)

find_package(GTest REQUIRED)
find_package(Threads REQUIRED)
find_package(httplib REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(prometheus-cpp REQUIRED)

# ── Unit tests ───────────────────────────────────────────────────────────────
add_executable(${PROJECT_NAME}_tests
  src/test_version.cpp
  src/test_store.cpp
  src/test_fleet.cpp
  src/test_fleet_build.cpp
  src/test_fleet_build_config.cpp
  src/test_fleet_research.cpp
  src/test_fleet_issue.cpp
  src/test_fleet_issue_config.cpp
  src/test_projects.cpp
  src/test_parse_port.cpp
  src/test_store_edge_cases.cpp
  src/test_store_concurrent.cpp
  src/test_store_concurrent_per_collection.cpp   # #184
  src/test_store_uncertainty_race.cpp
  src/test_routes.cpp
  src/test_routes_malformed.cpp
  src/test_routes_no_internal_leak.cpp   # #164
  src/test_nats_client.cpp
  src/test_peer_discovery.cpp
  src/test_server_limits.cpp
  src/test_circuit_breaker.cpp
  src/test_dead_letter_queue.cpp
  src/test_pagination.cpp
  src/test_store_hydration.cpp
  src/test_auth.cpp
  src/test_rate_limiter.cpp
  src/test_shutdown.cpp
  src/test_hmas_types.cpp
  src/test_orchestrator.cpp
  src/test_durable_epics.cpp
  src/test_planning_breakdown.cpp
  src/test_state_machine.cpp
  src/test_github_client.cpp
  src/test_agent_envelope.cpp
  src/test_orchestrator_persistence.cpp
  src/test_github_webhook.cpp
  src/test_routes_auth.cpp               # #175: previously orphaned, wired in
  src/test_routes_pagination_http.cpp    # #175
  src/test_routes_extra.cpp              # #175
)

target_compile_features(${PROJECT_NAME}_tests PRIVATE cxx_std_20)
set_target_properties(${PROJECT_NAME}_tests PROPERTIES CXX_EXTENSIONS OFF)

target_include_directories(${PROJECT_NAME}_tests
  PRIVATE
    ${PROJECT_SOURCE_DIR}/include
    ${PROJECT_SOURCE_DIR}/src
    ${PROJECT_SOURCE_DIR}/test/src)

# Suppress warnings from external headers in test binary
target_compile_options(${PROJECT_NAME}_tests PRIVATE
  -Wno-old-style-cast
  -Wno-useless-cast
  -Wno-conversion
  -Wno-sign-conversion
  -Wno-shadow
  -Wno-format-nonliteral
  -Wno-double-promotion
  -Wno-cast-align
)

target_link_libraries(${PROJECT_NAME}_tests
  PRIVATE
    ${PROJECT_NAME}::${PROJECT_NAME}
    Agamemnon_core
    agamemnon_peer_discovery
    GTest::gtest_main
    GTest::gmock
    httplib::httplib
    nats_static
    OpenSSL::SSL
    OpenSSL::Crypto
    Threads::Threads
    prometheus-cpp::core)

include(GoogleTest)
gtest_discover_tests(${PROJECT_NAME}_tests DISCOVERY_TIMEOUT 120)

# ── Route limits integration tests ───────────────────────────────────────────
add_executable(${PROJECT_NAME}_routes_tests src/test_routes_limits.cpp)

target_compile_features(${PROJECT_NAME}_routes_tests PRIVATE cxx_std_20)
set_target_properties(${PROJECT_NAME}_routes_tests PROPERTIES CXX_EXTENSIONS OFF)

target_compile_options(${PROJECT_NAME}_routes_tests PRIVATE
  -Wno-old-style-cast
  -Wno-useless-cast
  -Wno-conversion
  -Wno-sign-conversion
  -Wno-shadow
  -Wno-format-nonliteral
  -Wno-double-promotion
  -Wno-cast-align
)

target_include_directories(${PROJECT_NAME}_routes_tests
  PRIVATE
    ${PROJECT_SOURCE_DIR}/include
    ${PROJECT_SOURCE_DIR}/src
    ${PROJECT_SOURCE_DIR}/test/src)

target_link_libraries(${PROJECT_NAME}_routes_tests
  PRIVATE
    Agamemnon_core
    GTest::gtest_main
    httplib::httplib
    nats_static
    OpenSSL::SSL
    OpenSSL::Crypto
    Threads::Threads)

gtest_discover_tests(${PROJECT_NAME}_routes_tests DISCOVERY_TIMEOUT 120)

# ── Healthcheck binary tests (issue #279) ────────────────────────────────────
# Exercises the built Agamemnon_healthcheck binary end-to-end. Without this
# target test/src/test_healthcheck.cpp was orphaned and `ctest -R Healthcheck`
# silently matched zero tests.
add_executable(${PROJECT_NAME}_healthcheck_tests src/test_healthcheck.cpp)

target_compile_features(${PROJECT_NAME}_healthcheck_tests PRIVATE cxx_std_20)
set_target_properties(${PROJECT_NAME}_healthcheck_tests PROPERTIES CXX_EXTENSIONS OFF)

# Build the binary-under-test first, and tell the test where it landed
# ($<TARGET_FILE> is the absolute path — survives binaryDir/output-dir changes).
add_dependencies(${PROJECT_NAME}_healthcheck_tests ${PROJECT_NAME}_healthcheck)
target_compile_definitions(${PROJECT_NAME}_healthcheck_tests PRIVATE
  HEALTHCHECK_BINARY_PATH="$<TARGET_FILE:${PROJECT_NAME}_healthcheck>")

target_include_directories(${PROJECT_NAME}_healthcheck_tests
  PRIVATE
    ${PROJECT_SOURCE_DIR}/include
    ${PROJECT_SOURCE_DIR}/src)

target_compile_options(${PROJECT_NAME}_healthcheck_tests PRIVATE
  -Wno-old-style-cast
  -Wno-useless-cast
  -Wno-conversion
  -Wno-sign-conversion
  -Wno-shadow
  -Wno-format-nonliteral
  -Wno-double-promotion
  -Wno-cast-align)

target_link_libraries(${PROJECT_NAME}_healthcheck_tests
  PRIVATE
    GTest::gtest_main
    httplib::httplib
    Threads::Threads)

gtest_discover_tests(${PROJECT_NAME}_healthcheck_tests DISCOVERY_TIMEOUT 120)

# ── Integration tests ────────────────────────────────────────────────────────
add_executable(${PROJECT_NAME}_integration_tests
  src/integration/test_agent_endpoints.cpp
  src/integration/test_task_lifecycle.cpp
  src/integration/test_chaos_endpoints.cpp
  src/integration/test_peer_discovery_integration.cpp
  src/integration/test_api_version_header.cpp)

target_compile_features(${PROJECT_NAME}_integration_tests PRIVATE cxx_std_20)
set_target_properties(${PROJECT_NAME}_integration_tests PROPERTIES CXX_EXTENSIONS OFF)

target_include_directories(${PROJECT_NAME}_integration_tests
  PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/integration
    ${CMAKE_SOURCE_DIR}/include)

# Suppress warnings from external headers (httplib, nats) in test binary.
target_compile_options(${PROJECT_NAME}_integration_tests PRIVATE
  -Wno-old-style-cast
  -Wno-useless-cast
  -Wno-conversion
  -Wno-sign-conversion
  -Wno-shadow
  -Wno-format-nonliteral
  -Wno-double-promotion
  -Wno-cast-align)

target_link_libraries(${PROJECT_NAME}_integration_tests
  PRIVATE
    ${PROJECT_NAME}::${PROJECT_NAME}
    Agamemnon_core
    agamemnon_peer_discovery
    GTest::gtest_main
    httplib::httplib)

gtest_discover_tests(${PROJECT_NAME}_integration_tests
  PROPERTIES LABELS "integration")

# Durable transport always runs through its private-broker launcher. Registering
# it with CTest includes all eight cases in both the required hosted test jobs and
# scripts/run_ci_local.sh; a missing broker is a failure, never a skipped suite.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(AGAMEMNON_TEST_NATS_SERVER "nats-server" CACHE STRING
  "Broker executable used only for isolated JetStream test processes")
add_executable(${PROJECT_NAME}_durable_transport_tests src/test_nats_durable.cpp)
target_compile_features(${PROJECT_NAME}_durable_transport_tests PRIVATE cxx_std_20)
set_target_properties(${PROJECT_NAME}_durable_transport_tests PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(${PROJECT_NAME}_durable_transport_tests PRIVATE
  Agamemnon_core GTest::gtest_main Threads::Threads)
add_test(NAME fleet_jetstream COMMAND ${Python3_EXECUTABLE}
  ${CMAKE_CURRENT_SOURCE_DIR}/fleet/private_jetstream.py
  ${AGAMEMNON_TEST_NATS_SERVER} $<TARGET_FILE:${PROJECT_NAME}_durable_transport_tests>)
set_tests_properties(fleet_jetstream PROPERTIES LABELS "integration" TIMEOUT 60 RUN_SERIAL TRUE)

# Compile and exercise the distinct producer-byte receiver in the standard
# graph. Fixture mode does not substitute for the external Telemachy contract.
add_executable(${PROJECT_NAME}_epic_import fleet/import_epic.cpp)
target_compile_features(${PROJECT_NAME}_epic_import PRIVATE cxx_std_20)
set_target_properties(${PROJECT_NAME}_epic_import PROPERTIES CXX_EXTENSIONS OFF)
target_link_libraries(${PROJECT_NAME}_epic_import PRIVATE Agamemnon_core Threads::Threads)
add_test(NAME fleet_epic_receiver COMMAND ${Python3_EXECUTABLE}
  ${CMAKE_CURRENT_SOURCE_DIR}/fleet/private_jetstream.py
  ${AGAMEMNON_TEST_NATS_SERVER} $<TARGET_FILE:${PROJECT_NAME}_epic_import> --fixture)
set_tests_properties(fleet_epic_receiver PROPERTIES LABELS "integration" TIMEOUT 60 RUN_SERIAL TRUE)

# ── Ported HMAS agent executor + work-stealing tests (ADR-015) ───────────────
# Behavioural ports of Keystone's agent / work-stealing gtests, adapted to use
# Agamemnon's dependency-free core::InProcessRouter instead of Keystone's
# MessageBus. Exercises the full L0→L3 delegation/coordination paths and the
# work-stealing queue + scheduler.
add_executable(${PROJECT_NAME}_agents_tests
  src/agents/test_work_stealing_queue.cpp
  src/agents/test_work_stealing_scheduler.cpp
  src/agents/test_agent_concepts.cpp
  src/agents/test_basic_delegation.cpp
  src/agents/test_module_coordination.cpp
  src/agents/test_component_coordination.cpp
  # Coverage for ported executors that the behavioural suites did not reach:
  # core metrics, chaos failure injector, work-stealing PullOrSteal awaitables,
  # and the TaskAgent bash-execution strategy (ADR-015 port).
  src/agents/test_metrics.cpp
  src/agents/test_failure_injector.cpp
  src/agents/test_pull_or_steal.cpp
  src/agents/test_task_execution_strategy.cpp
  src/agents/test_logger.cpp
  src/agents/test_message_factory.cpp
  src/agents/test_agent_core.cpp)

target_compile_features(${PROJECT_NAME}_agents_tests PRIVATE cxx_std_20)
set_target_properties(${PROJECT_NAME}_agents_tests PROPERTIES CXX_EXTENSIONS OFF)

# Ported Keystone behavioural tests: exempt from clang-tidy / cppcheck (parity
# port, linted upstream — see agamemnon_agents target rationale).
set_target_properties(${PROJECT_NAME}_agents_tests PROPERTIES
  CXX_CLANG_TIDY ""
  CXX_CPPCHECK "")

target_compile_options(${PROJECT_NAME}_agents_tests PRIVATE
  -Wno-old-style-cast
  -Wno-useless-cast
  -Wno-conversion
  -Wno-sign-conversion
  -Wno-shadow
  -Wno-format-nonliteral
  -Wno-double-promotion
  -Wno-cast-align
  -Wno-unused-parameter
  -Wno-unused-variable)

target_link_libraries(${PROJECT_NAME}_agents_tests
  PRIVATE
    agamemnon_agents
    GTest::gtest_main
    GTest::gmock
    Threads::Threads)

gtest_discover_tests(${PROJECT_NAME}_agents_tests
  DISCOVERY_TIMEOUT 120
  PROPERTIES LABELS "agents")
