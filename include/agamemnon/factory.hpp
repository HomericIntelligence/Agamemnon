#pragma once

#include <cstddef>
#include <memory>
#include <mutex>
#include <string>

#include "nlohmann/json.hpp"

namespace httplib {
class Server;
}

namespace agamemnon {

class Store;
class AuthMiddleware;

struct FactoryResponse {
  int status;
  nlohmann::json body;
};

/// Durable GitHub-backed software factory task admission and transitions
/// (Odysseus ADR-027). Records persist as agamemnon-factory-task issues.
class FactoryService {
 public:
  /// Requires GitHub persistence and an active auth middleware.
  FactoryService(Store& store, const AuthMiddleware& auth);

  FactoryResponse create_task(const nlohmann::json& request);
  FactoryResponse get_task(const std::string& id);
  FactoryResponse list_tasks(std::size_t limit, std::size_t offset);
  FactoryResponse record_artifact(const std::string& id, const nlohmann::json& request);
  FactoryResponse record_verdict(const std::string& id, const nlohmann::json& request);
  FactoryResponse admit(const std::string& id, const nlohmann::json& request);
  FactoryResponse submit_work_request(const std::string& id, const nlohmann::json& request);
  FactoryResponse ask_clarification(const std::string& id, const nlohmann::json& request);
  FactoryResponse answer_clarification(const std::string& id, const std::string& question_id,
                                       const nlohmann::json& request);

 private:
  Store& store_;
  std::mutex mutex_;
};

/// Register the /v1/factory/* routes after API middleware.
void register_factory_routes(httplib::Server& server,
                             std::shared_ptr<FactoryService> service = nullptr);

}  // namespace agamemnon
