#pragma once

#include <memory>

// Forward declarations to avoid pulling in heavy headers here.
namespace httplib {
class Server;
}

namespace agamemnon {

class Store;
class NatsPublisher;
class RateLimiter;
class AuthMiddleware;
class MetricsRegistry;
class Orchestrator;
class FleetService;
class FleetResearchService;
class FleetIssueService;
class FactoryService;

/// Register all /v1/ route handlers on the given server.
/// Store, NatsPublisher, RateLimiter, AuthMiddleware, MetricsRegistry, and
/// Orchestrator are passed by reference; they must outlive the server (owned by
/// main). In production, pass a NatsClient (which derives from NatsPublisher).
/// In tests, pass a FakeNatsPublisher for call recording.
void register_routes(httplib::Server& server, Store& store, NatsPublisher& nats,
                     RateLimiter& rate_limiter, AuthMiddleware& auth, MetricsRegistry& metrics,
                     Orchestrator& orchestrator, std::shared_ptr<FleetService> fleet = nullptr,
                     std::shared_ptr<FleetResearchService> research = nullptr,
                     std::shared_ptr<FleetIssueService> issue = nullptr,
                     std::shared_ptr<FactoryService> factory = nullptr);

}  // namespace agamemnon
