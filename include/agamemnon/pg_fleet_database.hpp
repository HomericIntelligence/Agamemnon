#pragma once

#include "agamemnon/fleet_database.hpp"

#include <functional>
#include <libpq-fe.h>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace agamemnon {

/// PostgreSQL implementation of the durable Fleet record store (Refs #530).
///
/// One table per record kind, keyed by resource id plus generation, plus
/// normalized command and event tables and a conditional-write fence table.
/// A record's whole document (including its embedded commands and events) is
/// stored on its kind's row; the command and event rows are transactional
/// projections of the same write that give command ids a primary key and
/// event sequence numbers a durable, queryable home.
class PgFleetDatabase final : public FleetDatabase {
 public:
  explicit PgFleetDatabase(const std::string& conninfo);
  ~PgFleetDatabase() override;

  std::vector<FleetRecordRow> load_records() override;
  std::string create_record(const std::string& kind, const std::string& record_id,
                            const nlohmann::json& document) override;
  void update_record(const std::string& kind, const std::string& record_ref,
                     const nlohmann::json& document) override;
  std::optional<FleetFence> read_fence(const std::string& fence_key) override;
  FleetFence write_fence(const std::string& fence_key, const nlohmann::json& document,
                         const std::optional<std::string>& expected_token) override;

  std::vector<FleetRecordRow> load_hmas_tasks() override;
  std::string create_hmas_task(const std::string& record_id,
                               const nlohmann::json& document) override;
  void update_hmas_task(const std::string& record_ref, const nlohmann::json& document) override;

 private:
  struct ConnectionDeleter {
    void operator()(PGconn* connection) const;
  };
  struct ResultDeleter {
    void operator()(PGresult* result) const;
  };
  using Connection = std::unique_ptr<PGconn, ConnectionDeleter>;
  using Result = std::unique_ptr<PGresult, ResultDeleter>;

  void ensure_connected_();
  /// Run one parameterized statement; a dropped connection is reconnected and
  /// the statement retried once before failing.
  Result exec_(const std::string& sql, const std::vector<std::string>& params = {});
  void run_in_transaction_(const std::function<void()>& body);
  void bootstrap_();
  /// Insert the command projections carried by a record document.
  void write_commands_(const std::string& kind, const nlohmann::json& record,
                       const nlohmann::json& document);
  /// Insert the event projections carried by a record document.
  void write_events_(const nlohmann::json& record, const nlohmann::json& document);

  Connection connection_;
};

}  // namespace agamemnon
