#include "agamemnon/pg_fleet_database.hpp"

#include <map>
#include <stdexcept>
#include <string>
#include <utility>

namespace agamemnon {
namespace {

// One table per Fleet record kind, keyed by resource id plus generation.
const std::map<std::string, std::string>& record_tables() {
  static const std::map<std::string, std::string> tables{
      {"pools", "fleet_pools"},           {"workers", "fleet_workers"},
      {"sessions", "fleet_sessions"},     {"executions", "fleet_executions"},
      {"build-jobs", "fleet_build_jobs"},
  };
  return tables;
}

std::string record_table(const std::string& kind) {
  const auto& tables = record_tables();
  const auto found = tables.find(kind);
  if (found == tables.end()) throw std::runtime_error("unknown Fleet record kind: " + kind);
  return found->second;
}

// Idempotent bootstrap; executed once per connection inside one transaction.
const char* kSchemaDdl = R"sql(
CREATE TABLE IF NOT EXISTS fleet_schema (version integer PRIMARY KEY);
CREATE TABLE IF NOT EXISTS fleet_pools (
  row_id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
  record_id text NOT NULL UNIQUE,
  generation bigint NOT NULL,
  record jsonb NOT NULL,
  created_at timestamptz NOT NULL DEFAULT now(),
  updated_at timestamptz NOT NULL DEFAULT now()
);
CREATE TABLE IF NOT EXISTS fleet_workers (
  row_id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
  record_id text NOT NULL UNIQUE,
  generation bigint NOT NULL,
  record jsonb NOT NULL,
  created_at timestamptz NOT NULL DEFAULT now(),
  updated_at timestamptz NOT NULL DEFAULT now()
);
CREATE TABLE IF NOT EXISTS fleet_sessions (
  row_id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
  record_id text NOT NULL UNIQUE,
  generation bigint NOT NULL,
  record jsonb NOT NULL,
  created_at timestamptz NOT NULL DEFAULT now(),
  updated_at timestamptz NOT NULL DEFAULT now()
);
CREATE TABLE IF NOT EXISTS fleet_executions (
  row_id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
  record_id text NOT NULL UNIQUE,
  generation bigint NOT NULL,
  record jsonb NOT NULL,
  created_at timestamptz NOT NULL DEFAULT now(),
  updated_at timestamptz NOT NULL DEFAULT now()
);
CREATE TABLE IF NOT EXISTS fleet_build_jobs (
  row_id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
  record_id text NOT NULL UNIQUE,
  generation bigint NOT NULL,
  record jsonb NOT NULL,
  created_at timestamptz NOT NULL DEFAULT now(),
  updated_at timestamptz NOT NULL DEFAULT now()
);
CREATE TABLE IF NOT EXISTS fleet_commands (
  command_id text PRIMARY KEY,
  kind text NOT NULL,
  record_id text NOT NULL,
  generation bigint NOT NULL,
  ordinal integer NOT NULL,
  status text NOT NULL,
  command jsonb NOT NULL
);
CREATE TABLE IF NOT EXISTS fleet_events (
  seq bigint PRIMARY KEY,
  kind text NOT NULL,
  target_id text NOT NULL,
  event jsonb NOT NULL
);
CREATE TABLE IF NOT EXISTS fleet_fences (
  fence_key text PRIMARY KEY,
  document jsonb NOT NULL,
  revision bigint NOT NULL
);
CREATE TABLE IF NOT EXISTS hmas_tasks (
  row_id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
  record_id text NOT NULL UNIQUE,
  record jsonb NOT NULL,
  created_at timestamptz NOT NULL DEFAULT now(),
  updated_at timestamptz NOT NULL DEFAULT now()
);
INSERT INTO fleet_schema(version) VALUES (1) ON CONFLICT (version) DO NOTHING;
INSERT INTO fleet_schema(version) VALUES (2) ON CONFLICT (version) DO NOTHING;
)sql";

std::int64_t generation_of(const nlohmann::json& document) {
  const auto& record = document.at("record");
  if (record.contains("generation") && record.at("generation").is_number_integer())
    return record.at("generation").get<std::int64_t>();
  return 0;
}

}  // namespace

void PgFleetDatabase::ConnectionDeleter::operator()(PGconn* connection) const {
  if (connection) PQfinish(connection);
}

void PgFleetDatabase::ResultDeleter::operator()(PGresult* result) const {
  if (result) PQclear(result);
}

PgFleetDatabase::PgFleetDatabase(const std::string& conninfo) {
  connection_.reset(PQconnectdb(conninfo.c_str()));
  if (!connection_ || PQstatus(connection_.get()) != CONNECTION_OK)
    throw std::runtime_error(std::string("fleet database connection failed: ") +
                             (connection_ ? PQerrorMessage(connection_.get()) : "no connection"));
  bootstrap_();
}

PgFleetDatabase::~PgFleetDatabase() = default;

void PgFleetDatabase::ensure_connected_() {
  if (PQstatus(connection_.get()) == CONNECTION_OK) return;
  PQreset(connection_.get());
  if (PQstatus(connection_.get()) != CONNECTION_OK)
    throw std::runtime_error(std::string("fleet database connection failed: ") +
                             PQerrorMessage(connection_.get()));
}

PgFleetDatabase::Result PgFleetDatabase::exec_(const std::string& sql,
                                               const std::vector<std::string>& params) {
  std::vector<const char*> values;
  values.reserve(params.size());
  for (const auto& param : params) values.push_back(param.c_str());
  ensure_connected_();
  Result result(PQexecParams(connection_.get(), sql.c_str(), static_cast<int>(values.size()),
                             nullptr, values.empty() ? nullptr : values.data(), nullptr, nullptr,
                             0));
  if (result && (PQresultStatus(result.get()) == PGRES_COMMAND_OK ||
                 PQresultStatus(result.get()) == PGRES_TUPLES_OK))
    return result;
  // A dropped connection aborts the open transaction server-side; the next
  // operation reconnects lazily. Never retry a statement that may already be
  // part of an open transaction: the retry could commit outside it.
  throw std::runtime_error(std::string("fleet database statement failed: ") +
                           (PQstatus(connection_.get()) == CONNECTION_BAD
                                ? "connection lost"
                                : PQerrorMessage(connection_.get())));
}

void PgFleetDatabase::run_in_transaction_(const std::function<void()>& body) {
  exec_("BEGIN");
  try {
    body();
  } catch (...) {
    exec_("ROLLBACK");
    throw;
  }
  exec_("COMMIT");
}

void PgFleetDatabase::bootstrap_() {
  // The DDL is one multi-statement script executed atomically; prepared-
  // statement execution (PQexecParams) rejects multiple commands.
  Result result(PQexec(connection_.get(), kSchemaDdl));
  if (!result || PQresultStatus(result.get()) != PGRES_COMMAND_OK)
    throw std::runtime_error(std::string("fleet database schema bootstrap failed: ") +
                             PQerrorMessage(connection_.get()));
}

void PgFleetDatabase::write_commands_(const std::string& kind, const nlohmann::json& record,
                                      const nlohmann::json& document) {
  static const std::string sql =
      "INSERT INTO fleet_commands (command_id, kind, record_id, generation, ordinal, status, "
      "command) VALUES ($1, $2, $3, $4, $5, $6, $7::jsonb) "
      "ON CONFLICT (command_id) DO UPDATE SET kind = EXCLUDED.kind, record_id = "
      "EXCLUDED.record_id, "
      "generation = EXCLUDED.generation, ordinal = EXCLUDED.ordinal, status = EXCLUDED.status, "
      "command = EXCLUDED.command";
  const auto generation = std::to_string(generation_of(document));
  const auto record_id = record.at("id").get<std::string>();
  const auto& intents = document.value("commands", nlohmann::json::array());
  int ordinal = 0;
  for (const auto& intent : intents) {
    const auto command_id = intent.at("command").at("commandId").get<std::string>();
    exec_(sql, {command_id, kind, record_id, generation, std::to_string(ordinal),
                intent.value("status", ""), intent.dump()});
    ++ordinal;
  }
}

void PgFleetDatabase::write_events_(const nlohmann::json& record, const nlohmann::json& document) {
  static const std::string sql =
      "INSERT INTO fleet_events (seq, kind, target_id, event) VALUES ($1, $2, $3, $4::jsonb) "
      "ON CONFLICT (seq) DO NOTHING";
  const auto record_id = record.at("id").get<std::string>();
  const auto& events = document.value("events", nlohmann::json::array());
  for (const auto& event : events)
    exec_(sql, {std::to_string(event.at("seq").get<std::uint64_t>()),
                event.at("kind").get<std::string>(), record_id, event.dump()});
}

std::vector<FleetRecordRow> PgFleetDatabase::load_records() {
  std::vector<FleetRecordRow> rows;
  for (const auto& [kind, table] : record_tables()) {
    auto result = exec_("SELECT row_id, record FROM " + table + " ORDER BY row_id");
    const auto count = PQntuples(result.get());
    for (int row = 0; row < count; ++row)
      rows.push_back(FleetRecordRow{PQgetvalue(result.get(), row, 0),
                                    nlohmann::json::parse(PQgetvalue(result.get(), row, 1))});
  }
  return rows;
}

std::string PgFleetDatabase::create_record(const std::string& kind, const std::string& record_id,
                                           const nlohmann::json& document) {
  const auto table = record_table(kind);
  std::string ref;
  run_in_transaction_([&] {
    auto result = exec_("INSERT INTO " + table +
                            " (record_id, generation, record) VALUES ($1, $2, $3::jsonb) "
                            "RETURNING row_id",
                        {record_id, std::to_string(generation_of(document)), document.dump()});
    if (PQntuples(result.get()) != 1)
      throw std::runtime_error("fleet database did not acknowledge the record insert");
    ref = PQgetvalue(result.get(), 0, 0);
    write_commands_(kind, document.at("record"), document);
    write_events_(document.at("record"), document);
  });
  return ref;
}

void PgFleetDatabase::update_record(const std::string& kind, const std::string& record_ref,
                                    const nlohmann::json& document) {
  const auto table = record_table(kind);
  run_in_transaction_([&] {
    auto result = exec_("UPDATE " + table +
                            " SET record = $1::jsonb, generation = $2, updated_at = now() "
                            "WHERE row_id = $3",
                        {document.dump(), std::to_string(generation_of(document)), record_ref});
    if (std::string(PQcmdTuples(result.get())) != "1")
      throw std::runtime_error("fleet database record vanished before its update");
    write_commands_(kind, document.at("record"), document);
    write_events_(document.at("record"), document);
  });
}

std::vector<FleetRecordRow> PgFleetDatabase::load_hmas_tasks() {
  std::vector<FleetRecordRow> rows;
  auto result = exec_("SELECT row_id, record FROM hmas_tasks ORDER BY row_id");
  const auto count = PQntuples(result.get());
  for (int row = 0; row < count; ++row)
    rows.push_back(FleetRecordRow{PQgetvalue(result.get(), row, 0),
                                  nlohmann::json::parse(PQgetvalue(result.get(), row, 1))});
  return rows;
}

std::string PgFleetDatabase::create_hmas_task(const std::string& record_id,
                                              const nlohmann::json& document) {
  // One statement is atomic; the record_id UNIQUE constraint refuses a packet
  // whose creation fence already linked a row.
  auto result =
      exec_("INSERT INTO hmas_tasks (record_id, record) VALUES ($1, $2::jsonb) RETURNING row_id",
            {record_id, document.dump()});
  if (PQntuples(result.get()) != 1)
    throw std::runtime_error("fleet database did not acknowledge the HMAS task insert");
  return PQgetvalue(result.get(), 0, 0);
}

void PgFleetDatabase::update_hmas_task(const std::string& record_ref,
                                       const nlohmann::json& document) {
  auto result = exec_(
      "UPDATE hmas_tasks SET record = $1::jsonb, updated_at = now() "
      "WHERE row_id = $2",
      {document.dump(), record_ref});
  if (std::string(PQcmdTuples(result.get())) != "1")
    throw std::runtime_error("fleet database HMAS task vanished before its update");
}

std::optional<FleetFence> PgFleetDatabase::read_fence(const std::string& fence_key) {
  auto result =
      exec_("SELECT document, revision FROM fleet_fences WHERE fence_key = $1", {fence_key});
  if (PQntuples(result.get()) == 0) return std::nullopt;
  return FleetFence{fleet_fence_token(std::stoull(PQgetvalue(result.get(), 0, 1))),
                    nlohmann::json::parse(PQgetvalue(result.get(), 0, 0))};
}

FleetFence PgFleetDatabase::write_fence(const std::string& fence_key,
                                        const nlohmann::json& document,
                                        const std::optional<std::string>& expected_token) {
  if (!expected_token) {
    auto result = exec_(
        "INSERT INTO fleet_fences (fence_key, document, revision) "
        "VALUES ($1, $2::jsonb, 1) ON CONFLICT (fence_key) DO NOTHING "
        "RETURNING revision",
        {fence_key, document.dump()});
    if (PQntuples(result.get()) != 1)
      throw std::runtime_error("fleet fence already exists: " + fence_key);
    return FleetFence{fleet_fence_token(1), document};
  }
  auto result = exec_(
      "UPDATE fleet_fences SET document = $2::jsonb, revision = revision + 1 "
      "WHERE fence_key = $1 AND revision = $3 "
      "RETURNING revision",
      {fence_key, document.dump(), std::to_string(std::stoull(*expected_token))});
  if (PQntuples(result.get()) != 1)
    throw std::runtime_error("fleet fence revision conflict: " + fence_key);
  return FleetFence{fleet_fence_token(std::stoull(PQgetvalue(result.get(), 0, 0))), document};
}

}  // namespace agamemnon
