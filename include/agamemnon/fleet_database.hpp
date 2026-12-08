#pragma once

#include <cstdint>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

namespace agamemnon {

/// Conditional-write token for a durable Fleet fence.
///
/// The token is the fenced document's revision rendered as a zero-padded
/// 40-character decimal string, matching the revision tokens the GitHub fence
/// path produced, so Fleet's fence validation does not change.
struct FleetFence {
  std::string token;
  nlohmann::json document;
};

/// One hydrated Fleet control record.
struct FleetRecordRow {
  /// Durable row identifier; plays the role the GitHub issue number played.
  std::string record_ref;
  /// Full record document, including embedded commands and events.
  nlohmann::json document;
};

/// Durable store for Fleet control records and creation fences (Refs #530).
///
/// The durable record for every pool, worker, session, execution, build job,
/// command, and event lives in the fleet database; the NATS homeric-myrmidon
/// stream remains only the durable notification and acknowledgement spine.
/// Implementations must keep a record's document byte-identical across a
/// persist/hydrate round trip, and must enforce conditional (compare-and-
/// swap) fence writes so concurrent creation attempts quarantine safely.
class FleetDatabase {
 public:
  virtual ~FleetDatabase() = default;

  FleetDatabase(const FleetDatabase&) = delete;
  FleetDatabase& operator=(const FleetDatabase&) = delete;

  /// Load every record document, ordered by durable row identifier.
  virtual std::vector<FleetRecordRow> load_records() = 0;

  /// Insert a new record; returns its durable row identifier.
  virtual std::string create_record(const std::string& kind, const std::string& record_id,
                                    const nlohmann::json& document) = 0;

  /// Replace an existing record's document.
  virtual void update_record(const std::string& kind, const std::string& record_ref,
                             const nlohmann::json& document) = 0;

  /// Read a fence; empty when the fence key has never been written.
  virtual std::optional<FleetFence> read_fence(const std::string& fence_key) = 0;

  /// Write a fence. With `expected_token` the write is a compare-and-swap on
  /// the fenced document's revision; a stale or missing fence throws.
  virtual FleetFence write_fence(const std::string& fence_key, const nlohmann::json& document,
                                 const std::optional<std::string>& expected_token) = 0;

  // ── HMAS task packets ──────────────────────────────────────────────────
  // An HMAS task packet is execution state, not a task: its durable record is
  // this database and no GitHub issue is created to carry it. The canonical
  // planned issue a packet references stays the only GitHub artifact. Packet
  // documents are the raw hmas_task_to_json output — they carry no fleet
  // record/commands/events wrapper and no generation CAS protocol (Store
  // serializes packet writes under its own mutex).

  /// Load every HMAS task packet document, ordered by durable row identifier.
  virtual std::vector<FleetRecordRow> load_hmas_tasks() = 0;

  /// Insert an HMAS task packet; returns its durable row reference.
  /// A duplicate record id is refused, replacing the issue-POST creation fence.
  virtual std::string create_hmas_task(const std::string& record_id,
                                       const nlohmann::json& document) = 0;

  /// Replace an existing HMAS task packet's document.
  virtual void update_hmas_task(const std::string& record_ref, const nlohmann::json& document) = 0;

 protected:
  FleetDatabase() = default;
};

/// Render a fence revision as the canonical zero-padded 40-character token.
inline std::string fleet_fence_token(std::uint64_t revision) {
  auto text = std::to_string(revision);
  return std::string(40 - text.size(), '0') + text;
}

}  // namespace agamemnon
