#include "agamemnon/fake_fleet_database.hpp"
#include "agamemnon/fleet.hpp"
#include "agamemnon/fleet_issue.hpp"
#include "agamemnon/github_client.hpp"
#include "agamemnon/nats_client.hpp"
#include "agamemnon/orchestrator.hpp"
#include "agamemnon/store.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <nats.h>
#include <thread>

#include "../fleet/conditional_authority.hpp"
#include <gtest/gtest.h>

namespace agamemnon::test {
using namespace std::chrono_literals;
static bool wait_for(const std::function<bool()>& predicate) {
  for (int i = 0; i < 100; ++i) {
    if (predicate()) return true;
    std::this_thread::sleep_for(20ms);
  }
  return false;
}
class PrivateJetStream : public ::testing::Test {
 protected:
  void SetUp() override {
    const char* configured = std::getenv("AGAMEMNON_TEST_NATS_URL");
    ASSERT_NE(configured, nullptr) << "Use just fleet-jetstream-test; no default broker allowed";
    url = configured;
    ASSERT_TRUE(url.starts_with("nats://127.0.0.1:"));
    ASSERT_EQ(natsConnection_ConnectTo(&connection, url.c_str()), NATS_OK);
    ASSERT_EQ(natsConnection_JetStream(&js, connection, nullptr), NATS_OK);
  }
  void TearDown() override {
    jsCtx_Destroy(js);
    natsConnection_Destroy(connection);
  }
  std::string url;
  natsConnection* connection = nullptr;
  jsCtx* js = nullptr;
};
TEST_F(PrivateJetStream, OfflineReplayRetryAndDurableAcknowledgment) {
  const std::string subject = "hi.pipeline.epic.offline.registered";
  NatsClient publisher(url);
  ASSERT_TRUE(publisher.connect());
  publisher.ensure_streams(true);
  ASSERT_TRUE(publisher.publish_durable(subject, "{}", "offline-1"));
  std::atomic<int> calls{0};
  {
    NatsClient first(url);
    ASSERT_TRUE(first.connect());
    ASSERT_TRUE(first.subscribe_durable(
        "homeric-pipeline", subject, "test-offline",
        [&](auto&, auto&) {
          if (++calls == 1) throw std::runtime_error("GitHub write unavailable");
        },
        25));
    ASSERT_TRUE(wait_for([&] {
      jsConsumerInfo* info = nullptr;
      if (js_GetConsumerInfo(&info, js, "homeric-pipeline", "test-offline", nullptr, nullptr) !=
          NATS_OK)
        return false;
      const bool acked = calls == 2 && info->NumAckPending == 0 && info->AckFloor.Stream > 0;
      jsConsumerInfo_Destroy(info);
      return acked;
    }));
  }
  NatsClient second(url);
  ASSERT_TRUE(second.connect());
  ASSERT_TRUE(second.subscribe_durable(
      "homeric-pipeline", subject, "test-offline", [&](auto&, auto&) { ++calls; }, 25));
  std::this_thread::sleep_for(200ms);
  EXPECT_EQ(calls, 2);
}
TEST_F(PrivateJetStream, InvalidInputRequiresDurableQuarantine) {
  const std::string subject = "hi.pipeline.epic.invalid.registered";
  NatsClient client(url);
  ASSERT_TRUE(client.connect());
  client.ensure_streams(true);
  std::atomic<int> calls{0};
  ASSERT_TRUE(client.subscribe_durable(
      "homeric-pipeline", subject, "test-invalid",
      [&](auto&, auto&) {
        ++calls;
        throw std::invalid_argument("invalid_epic_envelope");
      },
      25));
  ASSERT_TRUE(client.publish_durable(subject, "malformed", "invalid-1"));
  ASSERT_TRUE(wait_for([&] {
    natsMsg* message = nullptr;
    auto status = js_GetLastMsg(&message, js, "homeric-pipeline",
                                "hi.pipeline.quarantine.test-invalid", nullptr, nullptr);
    if (status != NATS_OK) return false;
    auto value = nlohmann::json::parse(natsMsg_GetData(message),
                                       natsMsg_GetData(message) + natsMsg_GetDataLength(message));
    natsMsg_Destroy(message);
    return value["status"] == "quarantined" && value["sourceSubject"] == subject &&
           value["reason"] == "invalid_input";
  }));
  EXPECT_EQ(calls, 1);
}
TEST_F(PrivateJetStream, FleetOwnerAcknowledgementsRetainOnMyrmidonStream) {
  NatsClient client(url);
  ASSERT_TRUE(client.connect());
  client.ensure_streams(true);
  const std::string subject = "hi.fleet.acks.worker-1";
  const auto payload = json{{"eventId", "worker-1:1:fact-1"}, {"acknowledged", true}}.dump();
  ASSERT_TRUE(client.publish(subject, payload));
  natsMsg* retained = nullptr;
  ASSERT_EQ(js_GetLastMsg(&retained, js, "homeric-myrmidon", subject.c_str(), nullptr, nullptr),
            NATS_OK);
  EXPECT_EQ(std::string(natsMsg_GetData(retained), natsMsg_GetDataLength(retained)), payload);
  natsMsg_Destroy(retained);
}

TEST_F(PrivateJetStream, StrictPublishNeverFallsBackAndDeduplicates) {
  NatsClient client(url);
  ASSERT_TRUE(client.connect());
  client.ensure_streams(true);
  EXPECT_FALSE(client.publish_durable("no.stream", "{}", "missing-stream"));
  EXPECT_TRUE(client.publish_durable("hi.pipeline.epic.dedup.registered", "{}", "same-identity"));
  EXPECT_TRUE(client.publish_durable("hi.pipeline.epic.dedup.registered", "{}", "same-identity"));
  EXPECT_FALSE(
      client.publish_durable("hi.pipeline.epic.dedup.registered", "changed", "same-identity"));
  natsMsg* original = nullptr;
  ASSERT_EQ(js_GetLastMsg(&original, js, "homeric-pipeline", "hi.pipeline.epic.dedup.registered",
                          nullptr, nullptr),
            NATS_OK);
  EXPECT_EQ(std::string(natsMsg_GetData(original), natsMsg_GetDataLength(original)), "{}");
  natsMsg_Destroy(original);
}

TEST_F(PrivateJetStream, RawIdsDoNotCollideAcrossTaskControlAndFactSubjects) {
  NatsClient client(url);
  ASSERT_TRUE(client.connect());
  client.ensure_streams(true);
  const std::string raw_id = "shared-identity";
  const std::vector<std::pair<std::string, std::string>> cases{
      {"homeric-myrmidon", "hi.myrmidon.pipeline.task-agent.task.shared"},
      {"homeric-myrmidon", "hi.fleet.control.worker-1"},
      {"homeric-myrmidon", "hi.fleet.events.worker-1"},
      {"homeric-myrmidon", "hi.fleet.acks.worker-1"},
      {"homeric-pipeline", "hi.pipeline.epic.collision.registered"},
      {"homeric-tasks", "hi.tasks.mesh.shared.started"},
  };
  for (const auto& [stream, subject] : cases) {
    SCOPED_TRACE(subject);
    const auto payload = json{{"subject", subject}, {"commandId", raw_id}}.dump();
    EXPECT_TRUE(client.publish_durable(subject, payload, raw_id));
    natsMsg* retained = nullptr;
    ASSERT_EQ(js_GetLastMsg(&retained, js, stream.c_str(), subject.c_str(), nullptr, nullptr),
              NATS_OK);
    EXPECT_EQ(std::string(natsMsg_GetData(retained), natsMsg_GetDataLength(retained)), payload);
    natsMsg_Destroy(retained);
  }
}

class QuarantineUnavailable : public NatsClient {
 public:
  using NatsClient::NatsClient;
  bool publish_durable(const std::string& subject, const std::string& payload,
                       const std::string& id) override {
    return !subject.starts_with("hi.pipeline.quarantine.") &&
           NatsClient::publish_durable(subject, payload, id);
  }
};
TEST_F(PrivateJetStream, FailedQuarantineLeavesDeliveryUnacknowledgedAtBound) {
  QuarantineUnavailable client(url);
  ASSERT_TRUE(client.connect());
  client.ensure_streams(true);
  std::atomic<int> calls{0};
  const std::string subject = "hi.pipeline.epic.quarantine-unavailable.registered";
  ASSERT_TRUE(client.subscribe_durable(
      "homeric-pipeline", subject, "test-quarantine-unavailable",
      [&](auto&, auto&) {
        ++calls;
        throw std::invalid_argument("bad input");
      },
      25));
  ASSERT_TRUE(client.publish_durable(subject, "{}", "quarantine-unavailable-1"));
  ASSERT_TRUE(wait_for([&] { return calls == 3; }));
  std::this_thread::sleep_for(200ms);
  jsConsumerInfo* info = nullptr;
  ASSERT_EQ(js_GetConsumerInfo(&info, js, "homeric-pipeline", "test-quarantine-unavailable",
                               nullptr, nullptr),
            NATS_OK);
  // Processing is bounded, while transport can still redeliver until the
  // quarantine persistence acknowledgment is available.
  EXPECT_EQ(info->NumAckPending, 1);
  EXPECT_EQ(info->AckFloor.Stream, 0u);
  natsMsg* retained = nullptr;
  ASSERT_EQ(js_GetMsg(&retained, js, "homeric-pipeline", info->Delivered.Stream, nullptr, nullptr),
            NATS_OK);
  EXPECT_STREQ(natsMsg_GetSubject(retained), subject.c_str());
  natsMsg_Destroy(retained);
  EXPECT_EQ(calls, 3);
  jsConsumerInfo_Destroy(info);
  client.close();
  NatsClient recovered(url);
  ASSERT_TRUE(recovered.connect());
  std::atomic<int> extra_processing{0};
  ASSERT_TRUE(recovered.subscribe_durable(
      "homeric-pipeline", subject, "test-quarantine-unavailable",
      [&](auto&, auto&) {
        ++extra_processing;
        throw std::invalid_argument("bad input");
      },
      25));
  ASSERT_TRUE(wait_for([&] {
    natsMsg* quarantine = nullptr;
    if (js_GetLastMsg(&quarantine, js, "homeric-pipeline",
                      "hi.pipeline.quarantine.test-quarantine-unavailable", nullptr,
                      nullptr) != NATS_OK)
      return false;
    natsMsg_Destroy(quarantine);
    return true;
  }));
  EXPECT_EQ(extra_processing, 0);
}

TEST_F(PrivateJetStream, EphemeralOrEvictingStreamCannotBackDurableConsumer) {
  const char* subjects[] = {"hi.retention.>"};
  jsStreamConfig config;
  jsStreamConfig_Init(&config);
  config.Name = "test-retention";
  config.Subjects = subjects;
  config.SubjectsLen = 1;
  config.Storage = js_FileStorage;
  config.Retention = js_LimitsPolicy;
  config.MaxAge = 3600000000000LL;
  config.Duplicates = 120000000000LL;
  ASSERT_EQ(js_AddStream(nullptr, js, &config, nullptr, nullptr), NATS_OK);
  NatsClient client(url);
  ASSERT_TRUE(client.connect());
  EXPECT_FALSE(client.subscribe_durable("test-retention", "hi.retention.>", "unsafe-retention",
                                        [](auto&, auto&) {}));
}

TEST_F(PrivateJetStream, IncompatibleConsumerIsNotSilentlyReconfigured) {
  NatsClient client(url);
  ASSERT_TRUE(client.connect());
  client.ensure_streams(true);
  jsConsumerConfig config;
  jsConsumerConfig_Init(&config);
  config.Durable = "test-incompatible";
  config.FilterSubject = "hi.pipeline.epic.incompatible.registered";
  config.AckPolicy = js_AckNone;
  ASSERT_EQ(js_AddConsumer(nullptr, js, "homeric-pipeline", &config, nullptr, nullptr), NATS_OK);
  EXPECT_FALSE(client.subscribe_durable("homeric-pipeline", config.FilterSubject, config.Durable,
                                        [](auto&, auto&) {}));
}

TEST_F(PrivateJetStream, PerSubjectLimitNeverEvictsPriorDurableWork) {
  NatsClient client(url);
  ASSERT_TRUE(client.connect());
  client.ensure_streams(true);
  for (const bool reject_new : {false, true}) {
    SCOPED_TRACE(reject_new ? "reject new per subject" : "unsafe per-subject eviction");
    jsStreamInfo* info = nullptr;
    ASSERT_EQ(js_GetStreamInfo(&info, js, "homeric-pipeline", nullptr, nullptr), NATS_OK);
    info->Config->MaxMsgsPerSubject = 1;
    info->Config->DiscardNewPerSubject = reject_new;
    ASSERT_EQ(js_UpdateStream(nullptr, js, info->Config, nullptr, nullptr), NATS_OK);
    const std::string suffix = reject_new ? "reject" : "evict";
    const std::string subject = "hi.pipeline.epic.subject-limit-" + suffix + ".registered";
    const std::string original = "retained-registration";
    EXPECT_EQ(js_Publish(nullptr, js, subject.c_str(), original.data(),
                         static_cast<int>(original.size()), nullptr, nullptr),
              NATS_OK);
    EXPECT_FALSE(client.publish_durable(subject, "replacement", "subject-limit-" + suffix));
    EXPECT_EQ(client.subscribe_durable("homeric-pipeline", subject, "subject-limit-" + suffix,
                                       [](auto&, auto&) {}),
              reject_new);
    natsMsg* retained = nullptr;
    const auto found =
        js_GetLastMsg(&retained, js, "homeric-pipeline", subject.c_str(), nullptr, nullptr);
    EXPECT_EQ(found, NATS_OK);
    if (retained) {
      EXPECT_EQ(std::string(natsMsg_GetData(retained), natsMsg_GetDataLength(retained)), original);
      natsMsg_Destroy(retained);
    }
    // Restore the shared private test stream before the next test runs.
    info->Config->MaxMsgsPerSubject = -1;
    info->Config->DiscardNewPerSubject = false;
    EXPECT_EQ(js_UpdateStream(nullptr, js, info->Config, nullptr, nullptr), NATS_OK);
    jsStreamInfo_Destroy(info);
  }
}

TEST_F(PrivateJetStream, FleetControlAndFactsUseDurableMyrmidonStream) {
  // Upgrade a pre-Fleet stream in place while preserving its durable policy.
  // The private suite reuses one broker, so establish this case's legacy state.
  const auto deleted = js_DeleteStream(js, "homeric-myrmidon", nullptr, nullptr);
  ASSERT_TRUE(deleted == NATS_OK || deleted == NATS_NOT_FOUND);
  const char* legacy_subjects[] = {"hi.myrmidon.>"};
  jsStreamConfig legacy;
  jsStreamConfig_Init(&legacy);
  legacy.Name = "homeric-myrmidon";
  legacy.Subjects = legacy_subjects;
  legacy.SubjectsLen = 1;
  legacy.Storage = js_FileStorage;
  legacy.Retention = js_LimitsPolicy;
  legacy.MaxAge = 0;
  legacy.Duplicates = 120000000000LL;
  legacy.Discard = js_DiscardNew;
  legacy.MaxMsgs = -1;
  ASSERT_EQ(js_AddStream(nullptr, js, &legacy, nullptr, nullptr), NATS_OK);
  NatsClient publisher(url);
  ASSERT_TRUE(publisher.connect());
  publisher.ensure_streams(true);
  auto github = std::make_shared<MockGitHubClient>();
  auto db = std::make_shared<FakeFleetDatabase>();
  Store store(github);
  store.set_fleet_database(db);
  FleetService fleet(store, publisher, nullptr, "", nullptr, json::object(), json::object(),
                     json::object(), db);
  fleet.create("pools", {{"id", "pool"}, {"capacity", 1}});
  fleet.create("workers", {{"id", "worker-1"}, {"poolId", "pool"}, {"capacity", 1}});
  fleet.create("sessions", {{"id", "interactive"},
                            {"workerId", "worker-1"},
                            {"agentId", "agent-1"},
                            {"workspace", "/work/interactive"}});

  NatsClient attachment(url);
  ASSERT_TRUE(attachment.connect());
  std::atomic<int> deliveries{0};
  json delivered;
  ASSERT_TRUE(attachment.subscribe_durable(
      "homeric-myrmidon", "hi.fleet.control.worker-1", "admitted-agent-1",
      [&](const auto& subject, const auto& data) {
        EXPECT_EQ(subject, "hi.fleet.control.worker-1");
        delivered = json::parse(data);
        ++deliveries;
      },
      25));
  const json command{{"commandId", "interactive-start"},
                     {"idempotencyKey", "interactive-start"},
                     {"generation", 1},
                     {"payload", json::object()}};
  const auto admitted = fleet.command("sessions", "interactive", "start", command);
  ASSERT_TRUE(wait_for([&] {
    jsConsumerInfo* info = nullptr;
    if (js_GetConsumerInfo(&info, js, "homeric-myrmidon", "admitted-agent-1", nullptr, nullptr) !=
        NATS_OK)
      return false;
    const bool acknowledged =
        deliveries == 1 && info->NumAckPending == 0 && info->AckFloor.Stream > 0;
    jsConsumerInfo_Destroy(info);
    return acknowledged;
  }));
  EXPECT_EQ(admitted.at("status"), "pending");
  EXPECT_EQ(delivered.at("commandId"), "interactive-start");
  EXPECT_EQ(delivered.at("workerId"), "worker-1");
  EXPECT_EQ(fleet.command("sessions", "interactive", "start", command).at("command"),
            admitted.at("command"));
  std::this_thread::sleep_for(200ms);
  EXPECT_EQ(deliveries, 1) << "durable replay must retain the original command identity";

  const json fact{{"schema", "hi/fleet/v1"}, {"eventId", "interactive-fact-1"}};
  ASSERT_TRUE(publisher.publish_durable("hi.fleet.events.worker-1", fact.dump(),
                                        fact.at("eventId").get<std::string>()));
  natsMsg* retained = nullptr;
  ASSERT_EQ(js_GetLastMsg(&retained, js, "homeric-myrmidon", "hi.fleet.events.worker-1", nullptr,
                          nullptr),
            NATS_OK);
  const auto retained_fact = json::parse(
      natsMsg_GetData(retained), natsMsg_GetData(retained) + natsMsg_GetDataLength(retained));
  natsMsg_Destroy(retained);
  EXPECT_EQ(retained_fact, fact);
}

class AuthorityFixture : public ConditionalAuthority {
 public:
  AuthorityFixture() { reject_next_fence_write = true; }
  json import_work_issue(const std::string& owner, const std::string& name, int number,
                         ImportContext& context) override {
    context.checkpoint();
    EXPECT_EQ(owner + "/" + name, "homeric/composite");
    EXPECT_EQ(number, 42);
    return {{"repository",
             {{"id", "R_composite_fixture"},
              {"nameWithOwner", "homeric/composite"},
              {"issue",
               {{"__typename", "Issue"},
                {"id", "I_composite_fixture"},
                {"number", 42},
                {"url", "https://github.com/homeric/composite/issues/42"},
                {"state", "OPEN"},
                {"title", "Controlled composite epic"},
                {"body", "Explicit unreserved work namespace"}}}}}};
  }
  std::vector<json> list_issues_including_closed(std::string_view label) override {
    std::vector<json> result;
    for (auto& [id, issue] : created_issues)
      if (issue["label"] == label)
        result.push_back({{"number", std::stoi(id)}, {"body", issue["body"]}});
    return result;
  }
};
TEST_F(PrivateJetStream, RealBrokerEpicReplayAndCanonicalParentWakeWithFixtureAuthority) {
  NatsClient publisher(url);
  ASSERT_TRUE(publisher.connect());
  publisher.ensure_streams(true);
  const std::string subject = "hi.pipeline.epic.homeric-composite-42.registered";
  json envelope = {
      {"schema", "hi/v1"},
      {"msg_id", "composite-1"},
      {"workflow", "feature"},
      {"epic", {{"repo", "Homeric/composite"}, {"issue", 42}, {"key", "homeric-composite-42"}}},
      {"children", {43}}};
  ASSERT_TRUE(publisher.publish_durable(subject, envelope.dump(), "composite-1"));
  auto gh = std::make_shared<AuthorityFixture>();
  auto packets = std::make_shared<FakeFleetDatabase>();
  auto configuration = std::make_shared<IssueImportConfiguration>();
  configuration->state_branch = "import-state";
  configuration->repositories = json::array({{{"key", "composite"},
                                              {"repository", "homeric/composite"},
                                              {"repositoryId", "R_composite_fixture"}}});
  std::string brief_id;
  std::atomic<int> calls{0};
  {
    Store store(gh, configuration);
    store.set_fleet_database(packets);
    NatsClient transport(url);
    Orchestrator orch(store, transport);
    ASSERT_TRUE(transport.connect());
    ASSERT_TRUE(transport.subscribe_durable(
        "homeric-pipeline", subject, "test-composite",
        [&](auto& incoming, auto& data) {
          ++calls;
          brief_id = orch.on_epic_registered(incoming, data, true);
        },
        25));
    ASSERT_TRUE(wait_for([&] {
      jsConsumerInfo* info = nullptr;
      if (js_GetConsumerInfo(&info, js, "homeric-pipeline", "test-composite", nullptr, nullptr) !=
          NATS_OK)
        return false;
      bool ready = calls == 2 && info->NumAckPending == 0 && info->AckFloor.Stream > 0;
      jsConsumerInfo_Destroy(info);
      return ready;
    }));
    transport.close();
  }
  ASSERT_FALSE(brief_id.empty());
  EXPECT_EQ(gh->created_issues.size(), 1u);  // the brief; the root packet is a database record
  Store restarted(gh, configuration);
  restarted.set_fleet_database(packets);
  Orchestrator orch(restarted, publisher);
  auto parent = restarted.list_hmas_tasks_by_brief(brief_id).at(0);
  envelope["msg_id"] = "composite-2";
  envelope["epic"]["repo"] = "homeric/COMPOSITE";
  EXPECT_EQ(orch.on_epic_registered(subject, envelope.dump(), true), brief_id);
  HmasTask child;
  child.id = "composite-reviewed-child";
  child.brief_id = brief_id;
  child.parent_task_id = parent.id;
  child.layer = HmasLayer::L3_TaskAgent;
  child.state = TaskState::Completed;
  child.completed_at = now_iso8601();
  restarted.create_hmas_task(
      child);  // fake GitHub acknowledged canonical outcome, not a worker fact
  orch.reconcile_parent_wakeups();
  natsMsg* message = nullptr;
  const auto dispatch_subject = mesh_dispatch_subject("pipeline", "chief-architect", parent.id);
  ASSERT_EQ(
      js_GetLastMsg(&message, js, "homeric-myrmidon", dispatch_subject.c_str(), nullptr, nullptr),
      NATS_OK);
  auto wake = json::parse(natsMsg_GetData(message),
                          natsMsg_GetData(message) + natsMsg_GetDataLength(message));
  natsMsg_Destroy(message);
  EXPECT_EQ(wake["operation"], "child_completed");
  EXPECT_EQ(wake["completed_child_id"], child.id);
  EXPECT_EQ(restarted.get_hmas_task(parent.id)->state, TaskState::Decomposing);
  Store final_store(gh, configuration);
  final_store.set_fleet_database(packets);
  Orchestrator final_orch(final_store, publisher);
  EXPECT_NO_THROW(final_orch.reconcile_parent_wakeups());
}
}  // namespace agamemnon::test
