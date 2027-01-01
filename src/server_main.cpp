#include "agamemnon/auth.hpp"
#include "agamemnon/env_parse.hpp"
#include "agamemnon/factory.hpp"
#include "agamemnon/fleet.hpp"
#include "agamemnon/fleet_build_config.hpp"
#include "agamemnon/fleet_issue_config.hpp"
#include "agamemnon/fleet_research.hpp"
#include "agamemnon/metrics.hpp"
#include "agamemnon/nats_client.hpp"
#include "agamemnon/orchestrator.hpp"
#include "agamemnon/peer_discovery.hpp"
#include "agamemnon/pg_fleet_database.hpp"
#include "agamemnon/port_parse.hpp"
#include "agamemnon/projects.hpp"
#include "agamemnon/rate_limiter.hpp"
#include "agamemnon/route_limits.hpp"
#include "agamemnon/routes.hpp"
#include "agamemnon/store.hpp"
#include "agamemnon/version.hpp"

#define CPPHTTPLIB_NO_EXCEPTIONS
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <thread>

#include "httplib.h"

// File-scope pointers used by the signal trampoline.
// Set before sigaction(), nulled after cleanup to guard against late signals.
namespace {
std::atomic<bool>* g_shutdown_flag =
    nullptr;                           // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
httplib::Server* g_server = nullptr;   // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
std::jthread* g_reconciler = nullptr;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

void shutdown_handler(int /*sig*/) {
  if (g_shutdown_flag) {
    g_shutdown_flag->store(true, std::memory_order_relaxed);
  }
  if (g_reconciler) {
    g_reconciler->request_stop();
  }
  if (g_server) {
    g_server->stop();
  }
}
}  // namespace

int main() {
  // Disable stdout buffering for container logging
  std::cout.setf(std::ios::unitbuf);
  std::cerr.setf(std::ios::unitbuf);

  std::cout << agamemnon::kProjectName << " v" << agamemnon::kVersion << " starting...\n";

  // Validate required authorization before constructing any service that can
  // contact GitHub, discover peers, or attach to a work consumer.
  const char* api_key_env = std::getenv("AGAMEMNON_API_KEY");
  if (!api_key_env || std::string(api_key_env).empty()) {
    std::cerr << "[agamemnon] FATAL: AGAMEMNON_API_KEY is not set. Refusing to start.\n";
    return 1;
  }
  agamemnon::AuthMiddleware auth(api_key_env);

  const char* gh_token = std::getenv("GITHUB_TOKEN");
  auto optional_env = [](const char* name) -> std::optional<std::string> {
    const auto* value = std::getenv(name);
    return value ? std::optional<std::string>(value) : std::nullopt;
  };
  std::optional<agamemnon::NestorResearchConfig> research_config;
  try {
    research_config = agamemnon::research_import_configuration(
        optional_env("AGAMEMNON_NESTOR_URL"), optional_env("AGAMEMNON_NESTOR_API_KEY"),
        optional_env("AGAMEMNON_NESTOR_NAMESPACE"), gh_token && *gh_token);
  } catch (const std::exception&) {
    std::cerr << "[agamemnon] FATAL: invalid Nestor research import configuration\n";
    return 1;
  }
  std::shared_ptr<const agamemnon::IssueImportConfiguration> issue_config;
  try {
    issue_config = agamemnon::load_issue_import_configuration(
        optional_env("AGAMEMNON_ISSUE_INTAKE_CONFIG"),
        optional_env("AGAMEMNON_IMPORT_STATE_BRANCH"), gh_token && *gh_token,
        api_key_env && *api_key_env, research_config.has_value());
  } catch (const std::exception&) {
    std::cerr << "[agamemnon] FATAL: invalid issue intake configuration\n";
    return 1;
  }
  agamemnon::BuildConfiguration build_config;
  nlohmann::json build_artifacts;
  try {
    build_config =
        agamemnon::load_build_configuration(optional_env("AGAMEMNON_FLEET_BUILD_CONFIG"),
                                            gh_token && *gh_token, api_key_env && *api_key_env);
    build_artifacts = agamemnon::load_build_artifact_configuration(
        optional_env("AGAMEMNON_FLEET_BUILD_ARTIFACTS"), gh_token && *gh_token,
        api_key_env && *api_key_env);
  } catch (const std::exception&) {
    std::cerr << "[agamemnon] FATAL: invalid Fleet build configuration\n";
    return 1;
  }

  // ── Rate limiter (#359) ───────────────────────────────────────────────────
  // AGAMEMNON_-prefixed names; legacy RATE_LIMIT_* honoured with a warning.
  auto read_rate_env = [](const char* name, const char* legacy, double fallback) {
    if (auto v = agamemnon::parse_env_double(std::getenv(name))) return *v;
    if (auto v = agamemnon::parse_env_double(std::getenv(legacy))) {
      std::cerr << "[agamemnon] WARNING: " << legacy << " is deprecated; use " << name << "\n";
      return *v;
    }
    if (std::getenv(name) != nullptr || std::getenv(legacy) != nullptr) {
      std::cerr << "[agamemnon] WARNING: invalid " << name << " value; using default " << fallback
                << "\n";
    }
    return fallback;
  };
  const double rate_limit_rps = read_rate_env("AGAMEMNON_RATE_LIMIT_RPS", "RATE_LIMIT_RPS", 100.0);
  const double rate_limit_burst =
      read_rate_env("AGAMEMNON_RATE_LIMIT_BURST", "RATE_LIMIT_BURST", 2.0 * rate_limit_rps);
  agamemnon::RateLimiter rate_limiter(rate_limit_rps, rate_limit_burst);
  std::cout << "[agamemnon] rate limiting: " << rate_limit_rps << " req/s, burst "
            << rate_limit_burst << "\n";

  auto env_int = [](const char* name, int def) -> int {
    const char* v = std::getenv(name);
    return v ? std::stoi(v) : def;
  };

  auto reconcile_env = std::getenv("GITHUB_RECONCILE_INTERVAL_SEC");
  int reconcile_sec = reconcile_env ? std::stoi(reconcile_env) : 300;
  const char* port_env = std::getenv("PORT");
  int port = 8080;
  if (port_env) {
    auto result = agamemnon::parse_port(port_env);
    if (!result.port.has_value()) {
      std::cerr << "[agamemnon] WARNING: PORT=\"" << port_env << "\" is invalid (" << result.error
                << "), defaulting to " << port << "\n";
    } else {
      port = result.port.value();
    }
  }

  const int server_threads = env_int("SERVER_THREAD_COUNT", 8);
  const int read_timeout = env_int("SERVER_READ_TIMEOUT_SEC", 10);
  const int write_timeout = env_int("SERVER_WRITE_TIMEOUT_SEC", 10);

  // ── Metrics registry ─────────────────────────────────────────────────────
  agamemnon::MetricsRegistry metrics;

  // ── GitHub-backed store ──────────────────────────────────────────────────
  std::shared_ptr<agamemnon::IGitHubClient> gh_client;

  const char* gh_repo_env = std::getenv("GITHUB_REPO");
  std::string gh_repo = gh_repo_env ? gh_repo_env : "HomericIntelligence/Agamemnon";

  if (gh_token && gh_token[0] != '\0') {
    std::cout << "[agamemnon] GitHub persistence enabled (repo: " << gh_repo << ")\n";
    gh_client = std::make_shared<agamemnon::CurlGitHubClient>(gh_repo, gh_token);
  } else {
    std::cerr << "[agamemnon] WARNING: GITHUB_TOKEN not set — running in pure in-memory mode (no "
                 "persistence)\n";
  }

  agamemnon::Store store(gh_client, issue_config);
  store.set_metrics(&metrics);
  std::shared_ptr<agamemnon::FleetIssueService> issue;
  if (issue_config) {
    try {
      issue = std::make_shared<agamemnon::FleetIssueService>(store, issue_config, auth);
    } catch (const std::exception&) {
      std::cerr << "[agamemnon] FATAL: issue intake initialization failed\n";
      return 1;
    }
  }
  std::shared_ptr<agamemnon::FleetResearchService> research;
  if (research_config) {
    try {
      auto source = std::make_shared<agamemnon::CurlNestorIntakeSource>(*research_config);
      research = std::make_shared<agamemnon::FleetResearchService>(
          store, source, research_config->authority_namespace, auth);
    } catch (const std::exception&) {
      std::cerr << "[agamemnon] FATAL: research import initialization failed\n";
      return 1;
    }
  }
  // ── GitHub reconciliation (#165) ─────────────────────────────────────────
  // Heap-allocated so the signal trampoline's g_reconciler pointer never
  // holds a stack address (CodeQL cpp/stack-address-escape). Owned by main().
  auto reconciler = std::make_unique<std::jthread>();
  if (gh_client && reconcile_sec > 0) {
    *reconciler = std::jthread([&store, reconcile_sec](std::stop_token st) {
      while (!st.stop_requested()) {
        try {
          std::size_t n = store.reconcile_from_github();
          if (n) std::cout << "[agamemnon] reconcile applied " << n << " GitHub edits\n";
        } catch (const std::exception& e) {
          std::cerr << "[agamemnon] reconcile failed: " << e.what() << "\n";
        }
        for (int i = 0; i < reconcile_sec && !st.stop_requested(); ++i)
          std::this_thread::sleep_for(std::chrono::seconds(1));
      }
    });
  }

  // ── NATS client ──────────────────────────────────────────────────────────
  const char* nats_url_env = std::getenv("NATS_URL");
  std::string nats_url;
  if (nats_url_env) {
    nats_url = nats_url_env;
  } else {
    std::cout << "[agamemnon] NATS_URL not set — attempting Tailscale peer discovery\n";
    nats_url = agamemnon::discover_nats_url();
    if (nats_url.empty()) {
      nats_url = "nats://localhost:4222";
      std::cout << "[agamemnon] no Tailscale NATS peer found, falling back to " << nats_url << "\n";
    } else {
      std::cout << "[agamemnon] discovered NATS peer: " << nats_url << "\n";
    }
  }

  agamemnon::NatsClient nats(nats_url);
  nats.set_metrics(&metrics);

  // ── HMAS Orchestrator ────────────────────────────────────────────────────
  agamemnon::Orchestrator orchestrator(store, nats);

  // ── GitHub-triggered factory service ─────────────────────────────────────
  std::shared_ptr<agamemnon::FactoryService> factory;
  if (gh_client) {
    agamemnon::FactoryConfig factory_config;
    if (const char* assignee = std::getenv("AGAMEMNON_FACTORY_ASSIGNEE"))
      factory_config.factory_assignee = assignee;
    if (const char* merge_identity = std::getenv("AGAMEMNON_FACTORY_MERGE_IDENTITY"))
      factory_config.merge_identity = merge_identity;
    if (const char* budget = std::getenv("AGAMEMNON_FACTORY_REMEDIATION_BUDGET"))
      factory_config.remediation_budget = std::stoi(budget);
    if (const char* repos = std::getenv("AGAMEMNON_FACTORY_REPOS")) {
      std::stringstream stream(repos);
      std::string repository;
      while (std::getline(stream, repository, ',')) {
        const auto start = repository.find_first_not_of(" \t");
        const auto end = repository.find_last_not_of(" \t");
        if (start == std::string::npos) continue;
        factory_config.allowed_repositories.push_back(repository.substr(start, end - start + 1));
      }
    }
    try {
      factory = std::make_shared<agamemnon::FactoryService>(store, auth, std::move(factory_config),
                                                            &nats);
    } catch (const std::exception&) {
      std::cerr << "[agamemnon] FATAL: factory service initialization failed\n";
      return 1;
    }
  }
  const char* resolution_key = std::getenv("AGAMEMNON_FLEET_RESOLUTION_KEY");
  // ── Fleet database ────────────────────────────────────────────────────────
  // Fleet control records persist in PostgreSQL (Refs #530). The durable
  // record is the database; the NATS homeric-myrmidon stream remains only the
  // durable notification and acknowledgement spine. Without
  // AGAMEMNON_DATABASE_URL the Fleet routes report unavailability (503) just
  // as they did when GitHub persistence was absent.
  std::shared_ptr<agamemnon::FleetDatabase> fleet_database;
  if (const char* database_url = std::getenv("AGAMEMNON_DATABASE_URL");
      database_url && *database_url) {
    try {
      fleet_database = std::make_shared<agamemnon::PgFleetDatabase>(database_url);
    } catch (const std::exception& error) {
      std::cerr << "[agamemnon] FATAL: fleet database is unavailable: " << error.what() << "\n";
      return 1;
    }
  }
  // HMAS task packets are execution state: their durable record is this
  // database and no GitHub issue is created to carry one.
  store.set_fleet_database(fleet_database);

  // Explicit configuration enables only a derived ProjectV2 view. Failure here
  // is exposed through Fleet health and never substitutes for durable task state.
  nlohmann::json project_config = nullptr;
  // The launching operator selects this local file; no HTTP field supplies its path.
  if (const char* path = std::getenv("AGAMEMNON_PROJECTS_CONFIG"); path && *path) {
    try {
      std::ifstream input(path);
      if (!input) throw std::runtime_error("project configuration unreadable");
      input >> project_config;
    } catch (const std::exception&) {
      project_config = nlohmann::json::object();
    }
  }
  auto projects =
      std::make_shared<agamemnon::ProjectProjection>(gh_client, project_config, fleet_database);
  std::jthread project_reconciler;
  if (projects->health()["state"] == "pending") {
    project_reconciler = std::jthread([projects](std::stop_token stop) {
      while (!stop.stop_requested()) {
        projects->reconcile();
        for (int second = 0; second < 300 && !stop.stop_requested(); ++second)
          std::this_thread::sleep_for(std::chrono::seconds(1));
      }
    });
  }
  auto fleet = std::make_shared<agamemnon::FleetService>(
      store, nats, &orchestrator, resolution_key ? resolution_key : "", projects,
      build_config.catalog, build_config.authorities, build_artifacts, fleet_database);
  // GitHub-backed Fleet must not silently use Core epic delivery. Explicit
  // durable mode without GitHub is rejected before attaching a consumer.
  const char* durable_env = std::getenv("AGAMEMNON_DURABLE_EPICS");
  const bool durable_epics = gh_client || (durable_env && std::string(durable_env) == "1");
  if (durable_epics && !gh_client) {
    std::cerr << "[agamemnon] FATAL: durable epic delivery requires GitHub persistence\n";
    return 1;
  }
  std::jthread parent_reconciler;

  if (nats.connect()) {
    std::cout << "[agamemnon] connected to NATS at " << nats_url << "\n";
    nats.ensure_streams(durable_epics);

    // Worker journals retain facts until this durable-owner acknowledgment is
    // observed. Core NATS delivery alone is not a persistence acknowledgment.
    nats.subscribe(
        "hi.fleet.events.*", [fleet, &nats](const std::string& subject, const std::string& data) {
          try {
            auto fact = nlohmann::json::parse(data);
            auto result = fleet->on_worker_event(subject, fact);
            nats.publish("hi.fleet.acks." + fact.at("workerId").get<std::string>(), result.dump());
          } catch (const std::exception& error) {
            std::cerr << "[agamemnon] Fleet fact was not acknowledged: " << error.what() << "\n";
          }
        });

    // Subscribe to task state events published by myrmidons (ADR-013 §2):
    // hi.tasks.{team_id}.{task_id}.{started|completed|failed}. `started`
    // records the assignment (claim = assignment); `failed` drives Fail.
    nats.subscribe("hi.tasks.*.*.completed",
                   [&orchestrator](const std::string& subject, const std::string& data) {
                     orchestrator.on_myrmidon_completion(subject, data);
                   });
    nats.subscribe("hi.tasks.*.*.started",
                   [&orchestrator](const std::string& subject, const std::string& data) {
                     orchestrator.on_myrmidon_started(subject, data);
                   });
    nats.subscribe("hi.tasks.*.*.failed",
                   [&orchestrator](const std::string& subject, const std::string& data) {
                     orchestrator.on_myrmidon_failed(subject, data);
                   });

    if (durable_epics) {
      if (!nats.subscribe_durable(
              "homeric-pipeline", "hi.pipeline.epic.*.registered", "agamemnon-epics",
              [&orchestrator](const std::string& subject, const std::string& data) {
                orchestrator.on_epic_registered(subject, data, true);
              })) {
        std::cerr << "[agamemnon] FATAL: required durable epic attachment unavailable\n";
        nats.close();
        return 1;
      }
      parent_reconciler = std::jthread([&orchestrator](std::stop_token stop) {
        while (!stop.stop_requested()) {
          try {
            orchestrator.reconcile_parent_wakeups();
          } catch (const std::exception& error) {
            std::cerr << "[agamemnon] parent wakeup requires reconciliation: " << error.what()
                      << "\n";
          }
          for (int tick = 0; tick < 50 && !stop.stop_requested(); ++tick)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
      });
    } else {
      nats.subscribe("hi.pipeline.epic.*.registered",
                     [&orchestrator](const std::string& subject, const std::string& data) {
                       orchestrator.on_epic_registered(subject, data);
                     });
    }
  } else {
    if (durable_epics) {
      std::cerr << "[agamemnon] FATAL: durable Fleet requires a connected JetStream broker\n";
      return 1;
    }
    std::cerr << "[agamemnon] WARNING: running without NATS — events will be skipped\n";
  }

  // ── Factory label/outbox reconciliation ──────────────────────────────────
  // Retries label projection after GitHub failures and dispatches durable
  // outbox admissions once labels are confirmed. Crash-safe because both steps
  // are idempotent against durable task state.
  const int factory_reconcile_sec = env_int("AGAMEMNON_FACTORY_RECONCILE_SEC", 15);
  std::jthread factory_reconciler;
  if (factory && factory_reconcile_sec > 0) {
    factory_reconciler = std::jthread([factory, factory_reconcile_sec](std::stop_token stop) {
      while (!stop.stop_requested()) {
        try {
          const auto intake = factory->reconcile_intake();
          const auto labels = factory->reconcile_labels();
          const auto clarifications = factory->reconcile_clarifications();
          const auto pull_requests = factory->reconcile_pull_requests();
          const auto admissions = factory->reconcile_admissions();
          const auto outbox = factory->reconcile_outbox();
          if (intake.status == 200 && intake.body.value("admitted", 0) > 0)
            std::cout << "[agamemnon] factory intake reconcile admitted "
                      << intake.body.value("admitted", 0) << "\n";
          if (labels.status == 200 && labels.body.value("applied", 0) > 0)
            std::cout << "[agamemnon] factory label reconcile applied "
                      << labels.body.value("applied", 0) << "\n";
          if (clarifications.status == 200 && clarifications.body.value("published", 0) > 0)
            std::cout << "[agamemnon] factory clarification reconcile published "
                      << clarifications.body.value("published", 0) << "\n";
          if (pull_requests.status == 200 && pull_requests.body.value("invalidated", 0) > 0)
            std::cout << "[agamemnon] factory pull request reconcile invalidated "
                      << pull_requests.body.value("invalidated", 0) << "\n";
          if (admissions.status == 200 && admissions.body.value("admitted", 0) > 0)
            std::cout << "[agamemnon] factory admission reconcile admitted "
                      << admissions.body.value("admitted", 0) << "\n";
          if (outbox.status == 200 && outbox.body.value("dispatched", 0) > 0)
            std::cout << "[agamemnon] factory outbox dispatched "
                      << outbox.body.value("dispatched", 0) << "\n";
        } catch (const std::exception& error) {
          std::cerr << "[agamemnon] factory reconcile failed: " << error.what() << "\n";
        }
        for (int tick = 0; tick < factory_reconcile_sec && !stop.stop_requested(); ++tick)
          std::this_thread::sleep_for(std::chrono::seconds(1));
      }
    });
  }

  // ── HTTP server ───────────────────────────────────────────────────────────
  // Heap-allocated so g_server never holds a stack address (CodeQL
  // cpp/stack-address-escape). Owned by main(); nulled before return.
  auto server = std::make_unique<httplib::Server>();
  server->new_task_queue = [server_threads]() { return new httplib::ThreadPool(server_threads); };
  server->set_read_timeout(read_timeout);
  server->set_write_timeout(write_timeout);

  // ── Input length limits (#275) ─────────────────────────────────────────────
  // Built from AGAMEMNON_* env vars (with SERVER_REQUEST_SIZE_LIMIT_MB
  // back-compat for the body cap). Applied inside register_routes — both the
  // transport-layer payload cap and the per-field length checks read it, so
  // there is a single source of truth.
  const agamemnon::RouteLimits limits = agamemnon::RouteLimits::from_env();
  std::cout << "[agamemnon] input limits: name=" << limits.max_name_len
            << " label=" << limits.max_label_len << " description=" << limits.max_description_len
            << " subject=" << limits.max_subject_len << " program=" << limits.max_program_len
            << " body_bytes=" << limits.max_body_bytes << "\n";

  agamemnon::register_routes(*server, store, nats, rate_limiter, auth, metrics, orchestrator, fleet,
                             research, issue, factory, limits);

  // ── Signal handling ───────────────────────────────────────────────────────
  // Heap-allocated so the signal trampoline's g_shutdown_flag pointer never
  // holds a stack address (CodeQL cpp/stack-address-escape). Owned by main().
  auto shutdown_requested = std::make_unique<std::atomic<bool>>(false);
  g_shutdown_flag = shutdown_requested.get();
  g_server = server.get();
  g_reconciler = reconciler.get();

  struct sigaction sa = {};
  sa.sa_handler = shutdown_handler;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = SA_RESTART;
  sigaction(SIGTERM, &sa, nullptr);
  sigaction(SIGINT, &sa, nullptr);

  const auto* bind_address = agamemnon::server_bind_address(std::getenv("AGAMEMNON_BIND_ADDRESS"));
  std::cout << "[agamemnon] listening on " << bind_address << ":" << port << "\n";
  server->listen(bind_address, port);  // blocks until server.stop() is called

  // Null the static pointers before any further work so late signals are no-ops.
  g_server = nullptr;
  g_shutdown_flag = nullptr;
  g_reconciler = nullptr;

  if (shutdown_requested->load()) {
    std::cout << "[agamemnon] shutdown signal received — draining complete\n";
  }

  factory_reconciler.request_stop();
  if (factory_reconciler.joinable()) factory_reconciler.join();
  parent_reconciler.request_stop();
  if (parent_reconciler.joinable()) parent_reconciler.join();
  nats.close();
  return 0;
}
