#include "agamemnon/github_webhook.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <vector>

namespace agamemnon {

namespace {

constexpr std::string_view kSha256Prefix = "sha256=";
constexpr std::size_t kSha256HexLength = 64;

// Hex-decode a string into a buffer. Returns false if not valid hex.
bool hex_decode(std::string_view hex, std::vector<unsigned char>& output) {
  if (hex.size() % 2 != 0) return false;
  output.clear();
  output.reserve(hex.size() / 2);
  for (std::size_t i = 0; i < hex.size(); i += 2) {
    int high = std::isxdigit(hex[i]) ? std::stoi(std::string(1, hex[i]), nullptr, 16) : -1;
    int low = std::isxdigit(hex[i + 1]) ? std::stoi(std::string(1, hex[i + 1]), nullptr, 16) : -1;
    if (high == -1 || low == -1) return false;
    output.push_back(static_cast<unsigned char>((high << 4) | low));
  }
  return true;
}

}  // namespace

bool verify_github_signature(std::string_view secret, std::string_view header_value,
                             std::string_view raw_body) {
  // Empty secret always fails.
  if (secret.empty()) return false;

  // Header must be "sha256=<64-hex-chars>"
  if (header_value.size() != kSha256Prefix.size() + kSha256HexLength) return false;
  if (!header_value.starts_with(kSha256Prefix)) return false;

  std::string_view hex_sig = header_value.substr(kSha256Prefix.size());

  // Decode the hex signature.
  std::vector<unsigned char> expected_sig;
  if (!hex_decode(hex_sig, expected_sig)) return false;

  // Compute HMAC-SHA-256 using EVP_hmac (works on both OpenSSL 1.1 and 3.x).
  unsigned int sig_len = 0;
  std::array<unsigned char, EVP_MAX_MD_SIZE> computed_sig;

  const EVP_MD* md = EVP_sha256();
  if (!md) return false;

  if (!HMAC(md, secret.data(), static_cast<int>(secret.size()),
            reinterpret_cast<const unsigned char*>(raw_body.data()), raw_body.size(),
            computed_sig.data(), &sig_len)) {
    return false;
  }

  if (sig_len != expected_sig.size()) return false;

  // Constant-time comparison.
  return CRYPTO_memcmp(computed_sig.data(), expected_sig.data(), sig_len) == 0;
}

std::optional<NormalizedEvent> normalize_issues_event(const nlohmann::json& payload) {
  using json = nlohmann::json;

  // Extract action and filter.
  if (!payload.contains("action") || !payload["action"].is_string()) {
    return std::nullopt;
  }
  std::string action = payload["action"].get<std::string>();

  // Allowlist of actions we care about.
  static const std::array<std::string_view, 6> kAllowedActions = {
      "opened", "edited", "closed", "reopened", "labeled", "unlabeled"};

  if (std::find(kAllowedActions.begin(), kAllowedActions.end(), action) == kAllowedActions.end()) {
    return std::nullopt;
  }

  // Extract issue.
  if (!payload.contains("issue") || !payload["issue"].is_object()) {
    return std::nullopt;
  }
  const json& issue = payload["issue"];

  if (!issue.contains("number") || !issue["number"].is_number_integer()) {
    return std::nullopt;
  }
  if (!issue.contains("body") || !issue["body"].is_string()) {
    return std::nullopt;
  }

  // Look for the first agamemnon-* label.
  std::string entity_label;
  if (issue.contains("labels") && issue["labels"].is_array()) {
    for (const auto& label_obj : issue["labels"]) {
      if (!label_obj.is_object() || !label_obj.contains("name") || !label_obj["name"].is_string()) {
        continue;
      }
      std::string label_name = label_obj["name"].get<std::string>();
      if (label_name.starts_with("agamemnon-")) {
        entity_label = label_name;
        break;
      }
    }
  }

  if (entity_label.empty()) {
    return std::nullopt;
  }

  // Extract updated_at (RFC 3339 from GitHub).
  std::string updated_at;
  if (issue.contains("updated_at") && issue["updated_at"].is_string()) {
    updated_at = issue["updated_at"].get<std::string>();
  }

  // Build issue_shape: the minimal shape needed by parse_issue_entity_.
  json issue_shape = json::object();
  issue_shape["number"] = issue["number"].get<int>();
  issue_shape["body"] = issue["body"].get<std::string>();
  if (issue.contains("state") && issue["state"].is_string()) {
    issue_shape["state"] = issue["state"].get<std::string>();
  }

  return NormalizedEvent{
      .action = action,
      .entity_label = entity_label,
      .issue_shape = issue_shape,
      .updated_at = updated_at,
  };
}

std::optional<FactoryIssueEvent> normalize_factory_issue_event(const nlohmann::json& payload) {
  using json = nlohmann::json;

  if (!payload.is_object() || !payload.contains("action") || !payload["action"].is_string())
    return std::nullopt;
  const std::string action = payload["action"].get<std::string>();
  static const std::array<std::string_view, 7> kActions = {
      "opened", "edited", "reopened", "closed", "labeled", "unlabeled", "assigned"};
  if (std::find(kActions.begin(), kActions.end(), action) == kActions.end()) return std::nullopt;

  if (!payload.contains("repository") || !payload["repository"].is_object() ||
      !payload["repository"].contains("full_name") ||
      !payload["repository"]["full_name"].is_string())
    return std::nullopt;
  if (!payload.contains("issue") || !payload["issue"].is_object()) return std::nullopt;
  const json& issue = payload["issue"];
  if (!issue.contains("number") || !issue["number"].is_number_integer()) return std::nullopt;

  FactoryIssueEvent event;
  event.action = action;
  event.repository = payload["repository"]["full_name"].get<std::string>();
  event.issue = issue["number"].get<int>();
  if (issue.contains("labels") && issue["labels"].is_array()) {
    for (const auto& label : issue["labels"]) {
      if (!label.is_object() || !label.contains("name") || !label["name"].is_string()) continue;
      event.labels.push_back(label["name"].get<std::string>());
    }
  }
  if (issue.contains("assignees") && issue["assignees"].is_array()) {
    for (const auto& assignee : issue["assignees"]) {
      if (!assignee.is_object() || !assignee.contains("login") || !assignee["login"].is_string())
        continue;
      event.assignees.push_back(assignee["login"].get<std::string>());
    }
  }
  if (issue.contains("assignee") && issue["assignee"].is_object() &&
      issue["assignee"].contains("login") && issue["assignee"]["login"].is_string()) {
    const auto login = issue["assignee"]["login"].get<std::string>();
    if (std::find(event.assignees.begin(), event.assignees.end(), login) == event.assignees.end())
      event.assignees.push_back(login);
  }
  if (issue.contains("updated_at") && issue["updated_at"].is_string())
    event.updated_at = issue["updated_at"].get<std::string>();
  return event;
}

std::optional<FactoryPullRequestEvent> normalize_factory_pull_request_event(
    const nlohmann::json& payload) {
  using json = nlohmann::json;
  if (!payload.is_object() || !payload.contains("action") || !payload["action"].is_string())
    return std::nullopt;
  const std::string action = payload["action"].get<std::string>();
  static const std::array<std::string_view, 5> kActions = {"opened", "reopened", "synchronize",
                                                           "edited", "closed"};
  if (std::find(kActions.begin(), kActions.end(), action) == kActions.end()) return std::nullopt;
  if (!payload.contains("repository") || !payload["repository"].is_object() ||
      !payload["repository"].contains("full_name") ||
      !payload["repository"]["full_name"].is_string() || !payload.contains("pull_request") ||
      !payload["pull_request"].is_object())
    return std::nullopt;
  const auto& pull_request = payload["pull_request"];
  if (!pull_request.contains("number") || !pull_request["number"].is_number_integer() ||
      pull_request["number"].get<int>() <= 0 || !pull_request.contains("head") ||
      !pull_request["head"].is_object() || !pull_request["head"].contains("sha") ||
      !pull_request["head"]["sha"].is_string() || !pull_request.contains("base") ||
      !pull_request["base"].is_object() || !pull_request["base"].contains("ref") ||
      !pull_request["base"]["ref"].is_string() || !pull_request["base"].contains("sha") ||
      !pull_request["base"]["sha"].is_string())
    return std::nullopt;
  const std::string head_sha = pull_request["head"]["sha"].get<std::string>();
  const std::string base_ref = pull_request["base"]["ref"].get<std::string>();
  const std::string base_sha = pull_request["base"]["sha"].get<std::string>();
  auto valid_sha = [](const std::string& sha) {
    return sha.size() >= 7 && sha.size() <= 64 &&
           std::all_of(sha.begin(), sha.end(), [](unsigned char c) {
             return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
           });
  };
  if (!valid_sha(head_sha) || !valid_sha(base_sha) || base_ref.empty() || base_ref.size() > 256 ||
      !std::all_of(base_ref.begin(), base_ref.end(),
                   [](unsigned char c) { return !std::isspace(c) && !std::iscntrl(c); }))
    return std::nullopt;
  FactoryPullRequestEvent event;
  event.action = action;
  event.repository = payload["repository"]["full_name"].get<std::string>();
  event.pull_request = pull_request["number"].get<int>();
  event.head_sha = head_sha;
  event.base_ref = base_ref;
  event.base_sha = base_sha;
  return event;
}

}  // namespace agamemnon
