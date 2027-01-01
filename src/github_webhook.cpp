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

std::optional<FactoryIssueCommentEvent> normalize_factory_issue_comment_event(
    const nlohmann::json& payload) {
  using json = nlohmann::json;
  if (!payload.is_object() || !payload.contains("action") || !payload["action"].is_string())
    return std::nullopt;
  const auto action = payload["action"].get<std::string>();
  if (action != "created") return std::nullopt;
  if (!payload.contains("repository") || !payload["repository"].is_object() ||
      !payload["repository"].contains("full_name") ||
      !payload["repository"]["full_name"].is_string() || !payload.contains("issue") ||
      !payload["issue"].is_object() || !payload["issue"].contains("number") ||
      !payload["issue"]["number"].is_number_integer() || !payload.contains("comment") ||
      !payload["comment"].is_object())
    return std::nullopt;
  const auto& comment = payload["comment"];
  if (!comment.contains("body") || !comment["body"].is_string() ||
      !comment.contains("author_association") || !comment["author_association"].is_string() ||
      !comment.contains("user") || !comment["user"].is_object() ||
      !comment["user"].contains("login") || !comment["user"]["login"].is_string())
    return std::nullopt;
  const int issue = payload["issue"]["number"].get<int>();
  const auto repository = payload["repository"]["full_name"].get<std::string>();
  const auto login = comment["user"]["login"].get<std::string>();
  const auto association = comment["author_association"].get<std::string>();
  if (issue <= 0 || repository.empty() || login.empty() || association.empty()) return std::nullopt;
  FactoryIssueCommentEvent event;
  event.action = action;
  event.repository = repository;
  event.issue = issue;
  event.body = comment["body"].get<std::string>();
  event.author_login = login;
  event.author_association = association;
  return event;
}

namespace {

constexpr std::string_view kClarificationAnswerHeading = "### Factory clarification answer";

std::string trim_comment_text(std::string_view value) {
  std::size_t begin = 0;
  std::size_t end = value.size();
  while (begin < end && std::isspace(static_cast<unsigned char>(value[begin]))) ++begin;
  while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1]))) --end;
  return std::string(value.substr(begin, end - begin));
}

std::string strip_backticks(std::string value) {
  value = trim_comment_text(value);
  if (value.size() >= 2 && value.front() == '`' && value.back() == '`')
    return trim_comment_text(std::string_view(value).substr(1, value.size() - 2));
  return value;
}

bool parse_bool_text(std::string value, bool* result) {
  value = strip_backticks(std::move(value));
  for (auto& c : value) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  if (value == "true") {
    *result = true;
    return true;
  }
  if (value == "false") {
    *result = false;
    return true;
  }
  return false;
}

}  // namespace

std::optional<FactoryClarificationAnswerComment> parse_factory_clarification_answer_comment(
    std::string_view body) {
  std::vector<std::string> lines;
  std::size_t start = 0;
  while (start <= body.size()) {
    const auto next = body.find('\n', start);
    auto line = std::string(
        body.substr(start, next == std::string_view::npos ? std::string::npos : next - start));
    if (!line.empty() && line.back() == '\r') line.pop_back();
    lines.push_back(std::move(line));
    if (next == std::string_view::npos) break;
    start = next + 1;
  }

  int heading_index = -1;
  for (int i = 0; i < static_cast<int>(lines.size()); ++i) {
    if (trim_comment_text(lines[static_cast<std::size_t>(i)]) != kClarificationAnswerHeading)
      continue;
    if (heading_index >= 0) return std::nullopt;
    heading_index = i;
  }
  if (heading_index < 0) return std::nullopt;

  FactoryClarificationAnswerComment answer;
  bool has_question = false;
  bool has_scope = false;
  bool has_changes = false;
  std::vector<std::string> answer_lines;
  for (std::size_t i = static_cast<std::size_t>(heading_index + 1); i < lines.size(); ++i) {
    const auto trimmed = trim_comment_text(lines[i]);
    if (trimmed.starts_with("Question ID:")) {
      if (has_question) return std::nullopt;
      answer.question_id = strip_backticks(trimmed.substr(std::string_view("Question ID:").size()));
      if (answer.question_id.empty()) return std::nullopt;
      has_question = true;
      continue;
    }
    if (trimmed.starts_with("Scope revision:")) {
      if (has_scope) return std::nullopt;
      answer.scope_revision =
          strip_backticks(trimmed.substr(std::string_view("Scope revision:").size()));
      if (answer.scope_revision.empty()) return std::nullopt;
      has_scope = true;
      continue;
    }
    if (trimmed.starts_with("Changes requirements:")) {
      if (has_changes) return std::nullopt;
      if (!parse_bool_text(trimmed.substr(std::string_view("Changes requirements:").size()),
                           &answer.changes_requirements))
        return std::nullopt;
      has_changes = true;
      continue;
    }
    answer_lines.push_back(lines[i]);
  }
  if (!has_question || !has_scope) return std::nullopt;
  std::string text;
  for (const auto& line : answer_lines) {
    if (!text.empty()) text.push_back('\n');
    text += line;
  }
  answer.answer = trim_comment_text(text);
  if (answer.answer.empty()) return std::nullopt;
  return answer;
}

}  // namespace agamemnon
