#include "agamemnon/fleet_database.hpp"
#include "agamemnon/store.hpp"

#include <barrier>
#include <chrono>
#include <future>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

namespace agamemnon::test {
namespace {

// All observations are recorded at the actual fake fleet database boundary or
// after an actual Store call returns. No pre-call marker proves entry into a
// Store lock.
class UncertainFleetDatabase final : public FleetDatabase {
 public:
  std::promise<void> update_entered;
  std::promise<void> release_update;
  std::shared_future<void> release = release_update.get_future().share();

  std::vector<FleetRecordRow> load_hmas_tasks() override {
    std::lock_guard lock(mutex_);
    trace_.push_back({{"event", "hydrate"}});
    std::vector<FleetRecordRow> rows;
    for (const auto& [ref, document] : packets_) rows.push_back(FleetRecordRow{ref, document});
    uncertain_ = false;
    return rows;
  }

  std::string create_hmas_task(const std::string& record_id, const json& document) override {
    std::lock_guard lock(mutex_);
    trace_.push_back({{"event", "create"}, {"id", record_id}, {"uncertain", uncertain_}});
    if (uncertain_) violations_.push_back("new packet create before reconciliation");
    const auto ref = std::to_string(++next_ref_);
    packets_[ref] = document;
    return ref;
  }

  void update_hmas_task(const std::string& record_ref, const json& document) override {
    {
      std::lock_guard lock(mutex_);
      packets_.at(record_ref) = document;
      trace_.push_back({{"event", "update_committed"}, {"ref", record_ref}});
    }
    update_entered.set_value();
    release.wait();
    {
      std::lock_guard lock(mutex_);
      uncertain_ = true;
      trace_.push_back({{"event", "update_response_lost"}});
    }
    throw std::runtime_error("update response lost after commit");
  }

  void observed_snapshot(const std::vector<HmasTask>& tasks) {
    std::lock_guard lock(mutex_);
    bool found_seed = false;
    for (const auto& task : tasks) {
      if (task.id == "leaf") found_seed = true;
      trace_.push_back({{"event", "snapshot_returned"},
                        {"id", task.id},
                        {"state", task_state_to_string(task.state)},
                        {"uncertain", uncertain_}});
      if (uncertain_ && task.id == "leaf" && task.state == TaskState::Pending)
        violations_.push_back("stale HMAS snapshot after uncertain write");
    }
    if (!found_seed) throw std::logic_error("seed task absent from snapshot");
  }
  json evidence() {
    std::lock_guard lock(mutex_);
    return {{"trace", trace_}, {"violations", violations_}};
  }

  // Unused by this fixture.
  std::vector<FleetRecordRow> load_records() override { return {}; }
  std::string create_record(const std::string&, const std::string&, const json&) override {
    throw std::logic_error("fleet records are not exercised here");
  }
  void update_record(const std::string&, const std::string&, const json&) override {
    throw std::logic_error("fleet records are not exercised here");
  }
  std::optional<FleetFence> read_fence(const std::string&) override { return std::nullopt; }
  FleetFence write_fence(const std::string&, const json&,
                         const std::optional<std::string>&) override {
    throw std::logic_error("fences are not exercised here");
  }

 private:
  std::mutex mutex_;
  int next_ref_ = 0;
  bool uncertain_ = false;
  std::map<std::string, json> packets_;
  json trace_ = json::array();
  std::vector<std::string> violations_;
};

enum class WaitingOperation { Create, ReadOne, ReadLayer, ReadParent, ReadBrief };

class StoreUncertaintyRace : public ::testing::TestWithParam<WaitingOperation> {};

TEST_P(StoreUncertaintyRace, NoNewWriteOrStaleSnapshotBeforeReconciliation) {
  // Bounded stress: a barrier and short delay create contention but do not prove
  // that any waiter passed the hydration fast path. RED requires an observed
  // forbidden call/return in the fixture trace, not a scheduling assumption.
  constexpr int kAttempts = 8;
  constexpr int kWaiters = 8;
  for (int attempt = 0; attempt < kAttempts; ++attempt) {
    auto db = std::make_shared<UncertainFleetDatabase>();
    Store store;
    store.set_fleet_database(db);
    HmasTask initial;
    initial.id = "leaf";
    initial.layer = HmasLayer::L3_TaskAgent;
    initial.state = TaskState::Pending;
    initial.parent_task_id = "parent";
    initial.brief_id = "brief";
    store.create_hmas_task(initial);
    auto entered = db->update_entered.get_future();
    auto writer = std::async(std::launch::async, [&] {
      try {
        store.update_hmas_task_state(initial.id, TaskState::InProgress);
        return false;
      } catch (const std::runtime_error&) {
        return true;
      }
    });
    const bool did_enter = entered.wait_for(std::chrono::seconds{2}) == std::future_status::ready;
    if (!did_enter) {
      db->release_update.set_value();
      (void)writer.get();
      FAIL() << "the actual database update boundary was not reached";
    }

    std::barrier start{kWaiters + 1};
    std::vector<std::future<void>> waiters;
    for (int i = 0; i < kWaiters; ++i) {
      waiters.push_back(std::async(std::launch::async, [&, i] {
        start.arrive_and_wait();
        try {
          switch (GetParam()) {
            case WaitingOperation::Create: {
              auto next = initial;
              next.id = "next-" + std::to_string(i);
              store.create_hmas_task(next);
              break;
            }
            case WaitingOperation::ReadOne: {
              const auto task = store.get_hmas_task(initial.id);
              if (!task) throw std::logic_error("seed task disappeared");
              db->observed_snapshot({*task});
              break;
            }
            case WaitingOperation::ReadLayer:
              db->observed_snapshot(store.list_hmas_tasks_by_layer(initial.layer));
              break;
            case WaitingOperation::ReadParent:
              db->observed_snapshot(store.list_hmas_tasks_by_parent(initial.parent_task_id));
              break;
            case WaitingOperation::ReadBrief:
              db->observed_snapshot(store.list_hmas_tasks_by_brief(initial.brief_id));
              break;
          }
        } catch (const std::runtime_error&) {
          // An uncertain operation may fail closed. Fresh retry below must work.
        }
      }));
    }
    start.arrive_and_wait();
    std::this_thread::sleep_for(std::chrono::milliseconds{5});
    db->release_update.set_value();
    const bool lost_response = writer.get();
    for (auto& waiter : waiters) waiter.get();
    ASSERT_TRUE(lost_response);

    const auto evidence = db->evidence();
    const auto refreshed = store.get_hmas_task(initial.id);
    ASSERT_TRUE(refreshed.has_value());
    EXPECT_EQ(refreshed->state, TaskState::InProgress);
    if (!evidence.at("violations").empty()) {
      ADD_FAILURE() << "Observed forbidden ordering at attempt " << attempt << ":\n"
                    << evidence.dump(2);
      return;
    }
  }
}

INSTANTIATE_TEST_SUITE_P(HMAS, StoreUncertaintyRace,
                         ::testing::Values(WaitingOperation::Create, WaitingOperation::ReadOne,
                                           WaitingOperation::ReadLayer,
                                           WaitingOperation::ReadParent,
                                           WaitingOperation::ReadBrief),
                         [](const ::testing::TestParamInfo<WaitingOperation>& info) {
                           switch (info.param) {
                             case WaitingOperation::Create:
                               return "Create";
                             case WaitingOperation::ReadOne:
                               return "ReadOne";
                             case WaitingOperation::ReadLayer:
                               return "ReadLayer";
                             case WaitingOperation::ReadParent:
                               return "ReadParent";
                             case WaitingOperation::ReadBrief:
                               return "ReadBrief";
                           }
                           return "Unknown";
                         });

}  // namespace
}  // namespace agamemnon::test
