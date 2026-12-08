#include "agamemnon/fake_fleet_database.hpp"
#include "agamemnon/fleet_issue.hpp"
#include "agamemnon/github_client.hpp"
#include "agamemnon/nats_client.hpp"
#include "agamemnon/orchestrator.hpp"
#include "agamemnon/store.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <nats.h>
#include <thread>

#include "conditional_authority.hpp"

using namespace agamemnon;
using namespace std::chrono_literals;

namespace {
void require(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}
class Authority : public agamemnon::test::ConditionalAuthority {
 public:
  Authority() { reject_next_fence_write = true; }
  json import_work_issue(const std::string& owner, const std::string& name, int number,
                         ImportContext& context) override {
    context.checkpoint();
    require(owner + "/" + name == "homeric/repo" && number == 42,
            "fixture work identity differs from producer");
    return {{"repository",
             {{"id", "R_producer_fixture"},
              {"nameWithOwner", "homeric/repo"},
              {"issue",
               {{"__typename", "Issue"},
                {"id", "I_producer_fixture"},
                {"number", 42},
                {"url", "https://github.com/homeric/repo/issues/42"},
                {"state", "OPEN"},
                {"title", "Controlled producer epic"},
                {"body", "Explicit unreserved work namespace"}}}}}};
  }
  std::vector<json> list_issues_including_closed(std::string_view label) override {
    std::vector<json> result;
    for (const auto& [number, issue] : created_issues)
      if (issue["label"] == label)
        result.push_back({{"number", std::stoi(number)}, {"body", issue["body"]}});
    return result;
  }
};
class Transport : public NatsClient {
 public:
  using NatsClient::NatsClient;
  std::atomic<int> publications{0};
  bool publish_durable(const std::string& subject, const std::string& payload,
                       const std::string& id) override {
    ++publications;
    return NatsClient::publish_durable(subject, payload, id);
  }
};
struct BrokerInspection {
  natsConnection* connection = nullptr;
  jsCtx* js = nullptr;
  ~BrokerInspection() {
    jsCtx_Destroy(js);
    natsConnection_Destroy(connection);
  }
  std::uint64_t ack_floor(const std::string& consumer) const {
    jsConsumerInfo* info = nullptr;
    if (js_GetConsumerInfo(&info, js, "homeric-pipeline", consumer.c_str(), nullptr, nullptr) !=
        NATS_OK)
      return 0;
    auto sequence = info->NumAckPending == 0 ? info->AckFloor.Stream : 0;
    jsConsumerInfo_Destroy(info);
    return sequence;
  }
};
bool wait_for(const std::function<bool()>& predicate) {
  for (int i = 0; i < 150; ++i) {
    if (predicate()) return true;
    std::this_thread::sleep_for(20ms);
  }
  return false;
}
std::string bytes(const natsMsg* message) {
  return {natsMsg_GetData(message), static_cast<std::size_t>(natsMsg_GetDataLength(message))};
}
}  // namespace

int main(int argc, char** argv) {
  try {
    const bool fixture = argc == 2 && std::string_view(argv[1]) == "--fixture";
    require(fixture || argc == 3,
            "usage: fleet_epic_import CAPTURE_JSON LOOPBACK_NATS_URL | --fixture");
    const char* fixture_url = std::getenv("AGAMEMNON_TEST_NATS_URL");
    require(!fixture || fixture_url != nullptr, "fixture requires an isolated broker URL");
    const std::string url = fixture ? fixture_url : argv[2];
    const std::string prefix = "nats://127.0.0.1:";
    require(url.starts_with(prefix), "private loopback broker required");
    const auto port = url.substr(prefix.size());
    require(!port.empty() && port.find_first_not_of("0123456789") == std::string::npos,
            "invalid private broker port");
    BrokerInspection inspection;
    require(natsConnection_ConnectTo(&inspection.connection, url.c_str()) == NATS_OK,
            "private broker connection failed");
    require(natsConnection_JetStream(&inspection.js, inspection.connection, nullptr) == NATS_OK,
            "JetStream unavailable");
    json capture;
    if (fixture) {
      // CTest exercises this receiver with controlled bytes. The external
      // producer contract still supplies its independently captured exact body.
      NatsClient publisher(url);
      require(publisher.connect(), "fixture publisher connection failed");
      publisher.ensure_streams(true);
      const std::string subject = "hi.pipeline.epic.receiver-fixture.registered";
      const auto payload =
          json{{"schema", "hi/v1"},
               {"msg_id", "receiver-fixture-1"},
               {"epic", {{"repo", "homeric/repo"}, {"issue", 42}, {"key", "receiver-fixture"}}},
               {"children", {43, 44}},
               {"workflow", "feature"}}
              .dump();
      jsPubAck* acknowledgement = nullptr;
      const auto status =
          js_Publish(&acknowledgement, inspection.js, subject.c_str(), payload.data(),
                     static_cast<int>(payload.size()), nullptr, nullptr);
      const bool confirmed = status == NATS_OK && acknowledgement != nullptr;
      const auto sequence = confirmed ? acknowledgement->Sequence : 0;
      jsPubAck_Destroy(acknowledgement);
      require(confirmed, "fixture publication was not acknowledged");
      capture = {{"subject", subject}, {"payload", payload}, {"receipt", {{"seq", sequence}}}};
    } else {
      // Captures are operator-selected files, but they must remain beneath the
      // invocation directory. Canonicalization also prevents symlink escapes.
      const std::unique_ptr<char, decltype(&std::free)> root(realpath(".", nullptr), &std::free);
      const std::unique_ptr<char, decltype(&std::free)> resolved(realpath(argv[1], nullptr),
                                                                 &std::free);
      require(root && resolved, "capture path must resolve");
      std::string capture_prefix(root.get());
      if (!capture_prefix.ends_with('/')) capture_prefix += '/';
      const std::string path(resolved.get());
      require(path.size() > capture_prefix.size() && path.starts_with(capture_prefix) &&
                  std::filesystem::is_regular_file(path),
              "capture path must name a regular file beneath the working directory");
      std::ifstream input(path);
      capture = json::parse(input);
    }
    const auto subject = capture.at("subject").get<std::string>();
    const auto payload = capture.at("payload").get<std::string>();
    const auto envelope = json::parse(payload);
    const auto source_sequence = capture.at("receipt").at("seq").get<std::uint64_t>();
    natsMsg* raw = nullptr;
    require(js_GetMsg(&raw, inspection.js, "homeric-pipeline", source_sequence, nullptr, nullptr) ==
                NATS_OK,
            "producer message absent");
    const bool exact = subject == natsMsg_GetSubject(raw) && payload == bytes(raw);
    natsMsg_Destroy(raw);
    require(exact, "producer capture differs from actual broker bytes");

    auto github = std::make_shared<Authority>();
    auto configuration = std::make_shared<IssueImportConfiguration>();
    configuration->state_branch = "import-state";
    configuration->repositories = json::array({{{"key", "producer"},
                                                {"repository", "homeric/repo"},
                                                {"repositoryId", "R_producer_fixture"}}});
    // HMAS task packets are execution state in the fleet database; the brief
    // issue stays the only GitHub artifact of the graph.
    auto packets = std::make_shared<FakeFleetDatabase>();
    std::string brief;
    const std::string consumer = "producer-native-contract";
    std::atomic<int> deliveries{0};
    std::atomic<bool> failed_write_fenced{false};
    {
      Store store(github, configuration);
      store.set_fleet_database(packets);
      Transport transport(url);
      Orchestrator orchestrator(store, transport);
      require(transport.connect(), "consumer connection failed");
      transport.ensure_streams(true);
      require(transport.subscribe_durable(
                  "homeric-pipeline", subject, consumer,
                  [&](const auto& incoming, const auto& data) {
                    const int attempt = ++deliveries;
                    require(incoming == subject && data == payload, "consumer bytes changed");
                    try {
                      brief = orchestrator.on_epic_registered(incoming, data, true);
                    } catch (...) {
                      if (attempt == 1)
                        failed_write_fenced = github->created_issues.empty() &&
                                              transport.publications == 0 &&
                                              inspection.ack_floor(consumer) == 0;
                      throw;
                    }
                  },
                  25),
              "durable consumer attachment failed");
      require(wait_for([&] {
                return deliveries == 2 && inspection.ack_floor(consumer) >= source_sequence;
              }),
              "confirmed processing was not acknowledged");
      transport.close();
      require(failed_write_fenced, "failed GitHub write escaped the publication/ACK gate");
      require(transport.publications == 1, "unexpected initial dispatch count");
    }
    require(!brief.empty() && github->created_issues.size() == 1, "durable graph not unique");

    Transport publisher(url);
    require(publisher.connect(), "replay publisher connection failed");
    // Change only the transport dedup header to exercise receiver replay without
    // waiting for the broker window. The producer body remains byte-for-byte intact.
    require(publisher.publish_durable(subject, payload,
                                      envelope.at("msg_id").get<std::string>() + "-wire-replay"),
            "replay publication failed");
    Store restarted(github, configuration);
    restarted.set_fleet_database(packets);
    Transport transport(url);
    Orchestrator orchestrator(restarted, transport);
    require(transport.connect(), "restarted consumer connection failed");
    std::atomic<int> replayed{0};
    require(transport.subscribe_durable(
                "homeric-pipeline", subject, consumer,
                [&](const auto& incoming, const auto& data) {
                  require(data == payload, "replayed producer bytes changed");
                  require(orchestrator.on_epic_registered(incoming, data, true) == brief,
                          "restart created a different graph");
                  ++replayed;
                },
                25),
            "restart durable attachment failed");
    require(
        wait_for([&] { return replayed == 1 && inspection.ack_floor(consumer) > source_sequence; }),
        "replay not durably acknowledged");
    transport.close();
    require(transport.publications == 0 && github->created_issues.size() == 1,
            "replay duplicated graph or dispatch");

    const auto parent = restarted.list_hmas_tasks_by_brief(brief).at(0);
    require(parent.repo == envelope["epic"]["repo"].get<std::string>() &&
                parent.issue == envelope["epic"]["issue"].get<int>(),
            "canonical issue identity differs from producer");
    HmasTask child{};
    child.id = "producer-contract-reviewed-child";
    child.brief_id = brief;
    child.parent_task_id = parent.id;
    child.layer = HmasLayer::L3_TaskAgent;
    child.state = TaskState::Completed;
    child.completed_at = now_iso8601();
    restarted.create_hmas_task(child);  // Controlled canonical decision, not worker completion.
    Orchestrator wakeup(restarted, publisher);
    wakeup.reconcile_parent_wakeups();
    const auto dispatch = mesh_dispatch_subject("pipeline", "chief-architect", parent.id);
    require(js_GetLastMsg(&raw, inspection.js, "homeric-myrmidon", dispatch.c_str(), nullptr,
                          nullptr) == NATS_OK,
            "parent wakeup absent");
    const auto event = json::parse(bytes(raw));
    natsMsg_Destroy(raw);
    require(event["operation"] == "child_completed" && event["completed_child_id"] == child.id,
            "canonical child did not wake the parent");
    require(restarted.get_hmas_task(parent.id)->state == TaskState::Decomposing,
            "child completion incorrectly completed parent");
    std::cout << json({{"schema", "hi/fleet/native-producer-proof/v1"},
                       {"source", fixture ? "controlled-receiver-fixture" : "external-producer"},
                       {"exactBytes", payload.size()},
                       {"deliveries", deliveries.load()},
                       {"replays", replayed.load()},
                       {"initialBackingIssues", 2},
                       {"failedWriteFenced", failed_write_fenced.load()},
                       {"briefId", brief},
                       {"parentWakeup", event},
                       {"authority", "controlled-github-fixture"}})
                     .dump()
              << '\n';
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "native producer contract failed: " << error.what() << '\n';
    return 1;
  }
}
