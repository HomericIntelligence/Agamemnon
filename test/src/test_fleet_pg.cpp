#include "agamemnon/fake_nats_publisher.hpp"
#include "agamemnon/fleet.hpp"
#include "agamemnon/github_client.hpp"
#include "agamemnon/pg_fleet_database.hpp"
#include "agamemnon/store.hpp"

#include <cstdlib>
#include <libpq-fe.h>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

#include <gtest/gtest.h>

namespace agamemnon::test {
namespace {

/// Direct SQL access for assertions and per-test isolation (TRUNCATE).
class AdminConnection {
 public:
  explicit AdminConnection(const std::string& url) : connection_(PQconnectdb(url.c_str())) {
    if (PQstatus(connection_.get()) != CONNECTION_OK)
      throw std::runtime_error(PQerrorMessage(connection_.get()));
  }

  /// The private fixture provides an empty database; tests truncate to keep
  /// that clean-start property between cases.
  void truncate() {
    exec(
        "TRUNCATE fleet_pools, fleet_workers, fleet_sessions, fleet_executions, "
        "fleet_build_jobs, fleet_commands, fleet_events, fleet_fences, hmas_tasks");
  }

  /// Run a scalar query, e.g. a row count over a projection table.
  long long scalar(const std::string& sql) {
    auto* result = PQexec(connection_.get(), sql.c_str());
    if (!result || PQresultStatus(result) != PGRES_TUPLES_OK || PQntuples(result) != 1) {
      PQclear(result);
      throw std::runtime_error("fleet pg test scalar query failed");
    }
    const auto value = std::stoll(PQgetvalue(result, 0, 0));
    PQclear(result);
    return value;
  }

 private:
  struct Deleter {
    void operator()(PGconn* connection) const { PQfinish(connection); }
  };
  void exec(const std::string& sql) {
    auto* result = PQexec(connection_.get(), sql.c_str());
    if (!result || PQresultStatus(result) != PGRES_COMMAND_OK) {
      PQclear(result);
      throw std::runtime_error("fleet pg test truncate failed");
    }
    PQclear(result);
  }
  std::unique_ptr<PGconn, Deleter> connection_;
};

const char* database_url() {
  const auto* url = std::getenv("AGAMEMNON_TEST_DATABASE_URL");
  return url && *url ? url : nullptr;
}

class FleetDatabase : public ::testing::Test {
 protected:
  std::shared_ptr<PgFleetDatabase> db;
  FakeNatsPublisher publisher;
  Store store{std::make_shared<MockGitHubClient>()};
  std::optional<AdminConnection> admin;

  void SetUp() override {
    const auto* url = database_url();
    if (!url) GTEST_SKIP() << "AGAMEMNON_TEST_DATABASE_URL is not set";
    db = std::make_shared<PgFleetDatabase>(url);
    admin.emplace(url);
    admin->truncate();
    // HMAS task packets are execution state in this same database.
    store.set_fleet_database(db);
  }

  std::shared_ptr<FleetService> service() {
    return std::make_shared<FleetService>(store, publisher, nullptr, "", nullptr, json::object(),
                                          json::object(), json::object(), db);
  }

  void seed_task() {
    HmasTask task{};
    task.id = "task-1";
    task.layer = HmasLayer::L3_TaskAgent;
    task.state = TaskState::Pending;
    store.create_hmas_task(task);
  }

  /// A pool, a worker, an HMAS task, and a session on that worker.
  void seed_session(const std::string& id = "session-1") {
    auto fleet = service();
    fleet->create("pools", {{"id", "laptop"}, {"capacity", 2}});
    fleet->create("workers",
                  {{"id", "worker-1"}, {"poolId", "laptop"}, {"capacity", 1}, {"host", "laptop"}});
    seed_task();
    fleet->create("sessions", {{"id", id},
                               {"workerId", "worker-1"},
                               {"agentId", "agent-1"},
                               {"workspace", "/work/" + id},
                               {"taskId", "task-1"},
                               {"domain", "pipeline"},
                               {"hmasRole", "task-agent"},
                               {"issueUrl", "https://github.com/org/repo/issues/1"}});
  }

  json command(const std::string& id = "command-1") {
    return {
        {"commandId", id}, {"idempotencyKey", id}, {"generation", 1}, {"payload", json::object()}};
  }

  json fact(const std::string& status, const std::string& event = "event-1") {
    return {{"schema", "hi/fleet/v1"},
            {"workerId", "worker-1"},
            {"commandId", "command-1"},
            {"eventId", event},
            {"generation", 1},
            {"status", status},
            {"receipt", {{"stage", "implementation"}}}};
  }
};

TEST_F(FleetDatabase, CleanStartHydratesAnEmptyDatabase) {
  auto fleet = service();
  EXPECT_EQ(fleet->list("pools")["total"], 0);
  EXPECT_EQ(fleet->list("workers")["total"], 0);
  EXPECT_EQ(fleet->list("sessions")["total"], 0);
  EXPECT_EQ(fleet->list("executions")["total"], 0);
  EXPECT_EQ(fleet->list("build-jobs")["total"], 0);
  // Schema bootstrap is idempotent: a second connection re-runs the DDL.
  EXPECT_NO_THROW((void)std::make_shared<PgFleetDatabase>(database_url()));
}

TEST_F(FleetDatabase, EveryRecordKindRoundTripsThroughTheDatabase) {
  seed_session();
  auto fleet = service();
  fleet->create("executions", {{"id", "execution-1"},
                               {"workerId", "worker-1"},
                               {"agentId", "agent-2"},
                               {"workspace", "/work/execution-1"},
                               {"taskId", "task-1"},
                               {"domain", "pipeline"},
                               {"hmasRole", "task-agent"}});
  const json started = fleet->command("sessions", "session-1", "start", command());
  ASSERT_EQ(started["status"], "pending");

  // Every record kind survives in its own table keyed by resource id and
  // generation, with command and event projections alongside.
  EXPECT_EQ(admin->scalar("SELECT count(*) FROM fleet_pools"), 1);
  EXPECT_EQ(admin->scalar("SELECT count(*) FROM fleet_workers"), 1);
  EXPECT_EQ(admin->scalar("SELECT count(*) FROM fleet_sessions"), 1);
  EXPECT_EQ(admin->scalar("SELECT count(*) FROM fleet_executions"), 1);
  EXPECT_EQ(admin->scalar("SELECT count(*) FROM fleet_commands WHERE command_id = 'command-1'"), 1);
  EXPECT_EQ(admin->scalar("SELECT count(*) FROM fleet_events WHERE kind = 'sessions' AND "
                          "target_id = 'session-1'"),
            2);  // created + start.requested
  EXPECT_EQ(admin->scalar("SELECT generation FROM fleet_sessions WHERE record_id = 'session-1'"),
            1);

  // The build-jobs table round-trips at the database boundary: the whole
  // document comes back byte-identical.
  const json build_document{{"schema", "hi/fleet/v1"},
                            {"kind", "build-jobs"},
                            {"record", json{{"id", "build-x"}, {"generation", 1}}},
                            {"commands", json::array()},
                            {"events", json::array()}};
  const auto ref = db->create_record("build-jobs", "build-x", build_document);
  EXPECT_FALSE(ref.empty());
  auto rows = db->load_records();
  bool matched = false;
  for (const auto& row : rows)
    if (row.document == build_document) matched = true;
  EXPECT_TRUE(matched);
}

TEST_F(FleetDatabase, HydrationOnBootRestoresRecordsCommandsAndCursor) {
  seed_session();
  auto fleet = service();
  ASSERT_EQ(fleet->command("sessions", "session-1", "start", command())["status"], "pending");
  ASSERT_EQ(fleet->acknowledge("sessions", "session-1", fact("accepted"))["acknowledged"], true);
  const auto before = fleet->events(0);
  ASSERT_FALSE(before["events"].empty());
  const auto cursor = before["cursor"].get<std::uint64_t>();

  auto restarted = service();
  const auto record = restarted->get("sessions", "session-1");
  EXPECT_EQ(record["id"], "session-1");
  EXPECT_EQ(record["taskId"], "task-1");
  EXPECT_EQ(record["claimStatus"], "reserved");
  EXPECT_EQ(record["status"], "admitted");
  // Observability is cache-only and deliberately starts unknown after a boot.
  EXPECT_EQ(record["activity"], "unknown");
  EXPECT_EQ(record["observationState"], "reconciliation_required");
  const auto persisted = restarted->events(0);
  EXPECT_EQ(persisted["cursor"].get<std::uint64_t>(), cursor);
  EXPECT_EQ(persisted["events"], before["events"]);
  EXPECT_EQ(restarted->get_command("command-1")["status"], "accepted");
  // The control cursor continues after hydration instead of restarting.
  EXPECT_EQ(restarted->command("sessions", "session-1", "cancel", command("cancel-1"))["status"],
            "pending");
  EXPECT_GT(restarted->events(cursor)["events"].size(), 0u);
}

TEST_F(FleetDatabase, CommandAcknowledgementPersistsAcrossRestartAndReplaysIdempotently) {
  seed_session();
  ASSERT_EQ(service()->command("sessions", "session-1", "start", command())["status"], "pending");

  auto restarted = service();
  const auto acknowledged = restarted->acknowledge("sessions", "session-1", fact("accepted"));
  ASSERT_EQ(acknowledged["acknowledged"], true);
  EXPECT_EQ(restarted->get_command("command-1")["status"], "accepted");
  const auto facts = [&] {
    return admin->scalar(
        "SELECT jsonb_array_length(command->'facts') FROM fleet_commands "
        "WHERE command_id = 'command-1'");
  };
  ASSERT_EQ(facts(), 1);

  // A second restart replays the same acknowledgement without a duplicate fact.
  auto replayed = service();
  const auto replay = replayed->acknowledge("sessions", "session-1", fact("accepted"));
  ASSERT_EQ(replay["acknowledged"], true);
  EXPECT_EQ(replayed->get_command("command-1")["status"], "accepted");
  EXPECT_EQ(facts(), 1);
  // Acknowledged commands are durable: the receipt survives another boot.
  auto final_boot = service();
  EXPECT_EQ(final_boot->get_command("command-1")["status"], "accepted");
  EXPECT_EQ(facts(), 1);
}

TEST_F(FleetDatabase, HmasTaskPacketsRoundTripAndSurviveRestartInPostgres) {
  seed_task();
  // The packet lives in its own table, keyed by record id, with no generation.
  EXPECT_EQ(admin->scalar("SELECT count(*) FROM hmas_tasks"), 1);
  EXPECT_EQ(admin->scalar("SELECT record_id FROM hmas_tasks"), "task-1");

  // Round trip: the durable packet document is byte-identical.
  HmasTask expected{};
  expected.id = "task-1";
  expected.layer = HmasLayer::L3_TaskAgent;
  expected.state = TaskState::Pending;
  auto rows = db->load_hmas_tasks();
  ASSERT_EQ(rows.size(), 1u);
  EXPECT_EQ(rows.front().document, hmas_task_to_json(expected));

  // An acknowledged state write persists, and a fresh controller hydrates it
  // on boot with the document byte-identical.
  EXPECT_TRUE(store.update_hmas_task_state("task-1", TaskState::InProgress));
  rows = db->load_hmas_tasks();
  ASSERT_EQ(rows.size(), 1u);
  EXPECT_EQ(rows.front().document.at("state"), "InProgress");
  Store restarted{std::make_shared<MockGitHubClient>()};
  restarted.set_fleet_database(db);
  const auto hydrated = restarted.get_hmas_task("task-1");
  ASSERT_TRUE(hydrated.has_value());
  EXPECT_EQ(hydrated->state, TaskState::InProgress);
  EXPECT_EQ(hmas_task_to_json(*hydrated), rows.front().document);

  // A duplicate packet identity is refused by the record_id UNIQUE constraint.
  Store third{std::make_shared<MockGitHubClient>()};
  third.set_fleet_database(db);
  EXPECT_THROW(third.create_hmas_task(expected), std::runtime_error);
}

TEST_F(FleetDatabase, HmasTaskCleanStartHydratesAnEmptyPacketTable) {
  EXPECT_TRUE(db->load_hmas_tasks().empty());
  EXPECT_FALSE(store.get_hmas_task("absent").has_value());
}

TEST_F(FleetDatabase, FenceWritesAreConditionalAndTheirTokensAreCanonical) {
  const json creating{{"schema", "hi/fleet/create-attempt/v1"},
                      {"attemptId", "019698c2-1e26-7117-a2c1-066c04a4c23d"},
                      {"phase", "creating"},
                      {"kind", "pools"},
                      {"id", "laptop"},
                      {"request", json{{"id", "laptop"}, {"capacity", 2}}},
                      {"backingIssue", nullptr}};
  const auto first = db->write_fence("fleet-creation", creating, std::nullopt);
  EXPECT_EQ(first.token.size(), 40u);
  EXPECT_EQ(first.token, std::string(39, '0') + "1");
  EXPECT_EQ(first.document, creating);

  const auto found = db->read_fence("fleet-creation");
  ASSERT_TRUE(found.has_value());
  EXPECT_EQ(found->token, first.token);
  EXPECT_EQ(found->document, creating);
  EXPECT_FALSE(db->read_fence("other-fence").has_value());

  // An unconditional write over an existing fence is refused.
  EXPECT_THROW(db->write_fence("fleet-creation", creating, std::nullopt), std::runtime_error);
  // A stale conditional write is refused.
  json linked = creating;
  linked["phase"] = "linked";
  linked["backingIssue"] = "12";
  EXPECT_THROW(db->write_fence("fleet-creation", linked, std::string(39, '0') + "9"),
               std::runtime_error);
  const auto confirmed = db->write_fence("fleet-creation", linked, first.token);
  EXPECT_EQ(confirmed.token, std::string(39, '0') + "2");
  EXPECT_EQ(db->read_fence("fleet-creation")->document, linked);
}

}  // namespace
}  // namespace agamemnon::test
