#pragma once

#include "agamemnon/fleet_database.hpp"
#include "agamemnon/github_client.hpp"

#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace agamemnon {

/// In-memory FleetDatabase mirroring the conditional fence semantics the
/// Fleet fixtures previously exercised through MockGitHubClient, including
/// the failure injection the FailingGitHub fixture provided for the fleet
/// record path. Store-side (HMAS task) writes use the dedicated packet
/// methods below; no GitHub issue carries a packet.
class FakeFleetDatabase : public FleetDatabase {
 public:
  struct Record {
    std::string kind;
    std::string id;
    json document;

    Record() = default;
    /// Derive the kind and resource id from the document when seeding.
    explicit Record(json document)
        : kind(document.value("kind", "")),
          id(document.contains("record") ? document.at("record").value("id", "") : ""),
          document(std::move(document)) {}
    Record(std::string kind, std::string id, json document)
        : kind(std::move(kind)), id(std::move(id)), document(std::move(document)) {}

    bool operator==(const Record&) const = default;
  };

  // Failure injection on the fleet record write path.
  bool fail_create = false;               // create_record throws before commit
  bool empty_create = false;              // create_record returns "" without committing
  bool fail_create_after_commit = false;  // create commits, then the response is lost
  bool lose_create_response = false;      // build-fixture alias of fail_create_after_commit
  bool fail_update = false;               // update_record throws before commit
  bool reject_update = false;             // build-fixture alias of fail_update
  bool fail_after_commit = false;         // update commits, then the response is lost
  bool lose_update_response = false;      // build-fixture alias of fail_after_commit
  bool delay_next_create = false;         // create is withheld until complete_pending_create()
  bool fail_fence_read = false;           // read_fence throws
  bool reject_creating = false;           // "creating" fence write throws before commit
  bool reject_linked = false;             // "linked" fence write throws before commit
  bool lose_creating_response = false;    // "creating" fence commits, then the response is lost
  bool lose_linked_response = false;      // "linked" fence commits, then the response is lost
  bool corrupt_creating_ack = false;      // "creating" fence ack reports a wrong attemptId
  bool lose_next_fence_ack = false;       // next fence write commits, then the response is lost

  int create_attempts = 0;                      // create_record invocations
  std::map<std::string, int> attempts_by_kind;  // create_record invocations per kind
  int fence_writes = 0;                         // committed fence writes (shared revision counter)
  int writes = 0;                               // committed record writes (create + update)
  json fence_at_first_create = nullptr;         // fence document observed at the first create
  std::optional<Record> pending_create;         // withheld create_record payload

  std::map<std::string, Record> records;     // durable ref -> record
  std::map<std::string, FleetFence> fences;  // fence key -> fenced document

  std::vector<FleetRecordRow> load_records() override {
    std::vector<FleetRecordRow> rows;
    for (const auto& [ref, record] : records) rows.push_back(FleetRecordRow{ref, record.document});
    return rows;
  }

  std::string create_record(const std::string& kind, const std::string& record_id,
                            const json& document) override {
    ++create_attempts;
    ++attempts_by_kind[kind];
    if (create_attempts == 1)
      fence_at_first_create = fences.empty() ? json(nullptr) : fences.begin()->second.document;
    if (fail_create) throw std::runtime_error("fixture: fleet record create unavailable");
    if (delay_next_create) {
      delay_next_create = false;
      pending_create = Record{kind, record_id, document};
      throw std::runtime_error("fixture: fleet record create completion is delayed");
    }
    if (empty_create) return "";
    const auto ref = commit_record(kind, record_id, document);
    if (fail_create_after_commit || lose_create_response)
      throw std::runtime_error("fixture: create response lost after commit");
    return ref;
  }

  void update_record(const std::string& kind, const std::string& record_ref,
                     const json& document) override {
    if (fail_update || reject_update)
      throw std::runtime_error("fixture: fleet record update unavailable");
    auto& record = records.at(record_ref);
    record.kind = kind;
    record.id = document.at("record").at("id").get<std::string>();
    record.document = document;
    ++writes;
    if (fail_after_commit || lose_update_response)
      throw std::runtime_error("fixture: update response lost after commit");
  }

  // HMAS task packet store: raw hmas_task_to_json documents, no fleet wrapper.
  bool fail_hmas_create = false;       // create_hmas_task throws before commit
  bool empty_hmas_create = false;      // create_hmas_task returns "" without committing
  bool fail_all_hmas_updates = false;  // every update_hmas_task throws
  int fail_hmas_update = 0;            // when > 0, exactly the Nth update_hmas_task throws

  int hmas_create_attempts = 0;                  // create_hmas_task invocations
  int hmas_update_attempts = 0;                  // update_hmas_task invocations
  int hmas_writes = 0;                           // committed hmas writes (create + update)
  std::map<std::string, json> hmas_records;      // durable ref -> packet document
  std::map<std::string, std::string> hmas_refs;  // packet id -> durable ref

  std::vector<FleetRecordRow> load_hmas_tasks() override {
    std::vector<FleetRecordRow> rows;
    for (const auto& [ref, document] : hmas_records) rows.push_back(FleetRecordRow{ref, document});
    return rows;
  }

  std::string create_hmas_task(const std::string& record_id, const json& document) override {
    ++hmas_create_attempts;
    if (fail_hmas_create) throw std::runtime_error("fixture: hmas task create unavailable");
    if (empty_hmas_create) return "";
    // Mirror the database's record_id UNIQUE constraint.
    if (hmas_refs.contains(record_id))
      throw std::runtime_error("fixture: duplicate hmas task id: " + record_id);
    const auto ref = std::to_string(++next_ref_);
    hmas_records[ref] = document;
    hmas_refs[record_id] = ref;
    ++hmas_writes;
    if (fail_create_after_commit)
      throw std::runtime_error("fixture: create response lost after commit");
    return ref;
  }

  void update_hmas_task(const std::string& record_ref, const json& document) override {
    ++hmas_update_attempts;
    if (fail_all_hmas_updates || (fail_hmas_update > 0 && hmas_update_attempts == fail_hmas_update))
      throw std::runtime_error("fixture: hmas task update unavailable");
    auto& record = hmas_records.at(record_ref);
    hmas_refs.erase(record.value("id", ""));
    hmas_refs[document.value("id", "")] = record_ref;
    record = document;
    ++hmas_writes;
  }

  std::optional<FleetFence> read_fence(const std::string& fence_key) override {
    if (fail_fence_read) throw std::runtime_error("fixture: fence read unavailable");
    const auto found = fences.find(fence_key);
    if (found == fences.end()) return std::nullopt;
    return found->second;
  }

  FleetFence write_fence(const std::string& fence_key, const json& document,
                         const std::optional<std::string>& expected_token) override {
    const auto found = fences.find(fence_key);
    if ((!expected_token && found != fences.end()) ||
        (expected_token && (found == fences.end() || *expected_token != found->second.token)))
      throw std::runtime_error("mock conditional fence conflict");
    const bool creating = document.value("phase", "") == "creating";
    if ((creating && reject_creating) || (!creating && reject_linked))
      throw std::runtime_error("fixture: fence write rejected");
    const auto revision = std::to_string(++fence_writes);
    FleetFence confirmed{fleet_fence_token(static_cast<std::uint64_t>(fence_writes)), document};
    fences[fence_key] = confirmed;
    if ((creating && lose_creating_response) || (!creating && lose_linked_response) ||
        std::exchange(lose_next_fence_ack, false))
      throw std::runtime_error("fixture: fence committed but readback was lost");
    if (creating && corrupt_creating_ack) {
      auto corrupted = confirmed;
      corrupted.document["attemptId"] = "wrong-attempt";
      return corrupted;
    }
    return confirmed;
  }

  /// Commit the withheld create; returns its durable reference.
  std::string complete_pending_create() {
    const auto pending = *pending_create;
    pending_create.reset();
    return commit_record(pending.kind, pending.id, pending.document);
  }

  /// Insert a record directly (test seeding); returns its durable reference.
  std::string seed(const json& document) {
    return commit_record(document.at("kind").get<std::string>(),
                         document.at("record").at("id").get<std::string>(), document);
  }

  /// Insert an HMAS task packet directly (test seeding); returns its durable reference.
  std::string seed_hmas(const std::string& record_id, const json& document) {
    return create_hmas_task(record_id, document);
  }

 private:
  int next_ref_ = 0;
  std::string commit_record(const std::string& kind, const std::string& record_id,
                            const json& document) {
    const auto ref = std::to_string(++next_ref_);
    records[ref] = Record{kind, record_id, document};
    ++writes;
    return ref;
  }
};

}  // namespace agamemnon
