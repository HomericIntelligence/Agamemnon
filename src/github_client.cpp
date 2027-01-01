#include "agamemnon/github_client.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <curl/curl.h>
#include <iostream>
#include <limits>
#include <memory>
#include <openssl/evp.h>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace agamemnon {

namespace {

std::string base64_decode(const std::string& body);

size_t write_callback(char* ptr, size_t size, size_t nmemb, void* userdata) {
  auto* buf = static_cast<std::string*>(userdata);
  buf->append(ptr, size * nmemb);
  return size * nmemb;
}

/// Header callback — captures the value of the Retry-After header.
size_t header_callback(char* buffer, size_t size, size_t nitems, void* userdata) {
  auto* retry_after = static_cast<std::string*>(userdata);
  std::string line(buffer, size * nitems);

  // Header lines look like "Retry-After: 30\r\n"
  static constexpr std::string_view kPrefix = "retry-after:";
  std::string lower = line;
  std::transform(lower.begin(), lower.end(), lower.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  if (lower.rfind(kPrefix, 0) == 0) {
    std::string val = line.substr(kPrefix.size());
    // Strip leading/trailing whitespace and CRLF.
    auto start = val.find_first_not_of(" \t\r\n");
    auto end = val.find_last_not_of(" \t\r\n");
    if (start != std::string::npos) {
      *retry_after = val.substr(start, end - start + 1);
    }
  }
  return size * nitems;
}

/// Returns true when the HTTP status should be retried.
bool is_transient_status(long status) noexcept {
  // 429 Too Many Requests and all 5xx Server Errors are transient.
  return status == 429 || (status >= 500 && status < 600);
}

void validate_github_repository_slug(const std::string& repository) {
  const auto slash = repository.find('/');
  auto valid_part = [](std::string_view part) {
    return !part.empty() && part.size() <= 100 && part != "." && part != ".." &&
           std::all_of(part.begin(), part.end(), [](unsigned char c) {
             return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                    c == '-' || c == '_' || c == '.';
           });
  };
  if (slash == std::string::npos || repository.find('/', slash + 1) != std::string::npos ||
      !valid_part(repository.substr(0, slash)) || !valid_part(repository.substr(slash + 1)))
    throw std::invalid_argument("invalid GitHub repository");
}

}  // namespace

// ── CurlGitHubClient ─────────────────────────────────────────────────────────

CurlGitHubClient::CurlGitHubClient(std::string repo, std::string token)
    : repo_(std::move(repo)), token_(std::move(token)) {
  curl_global_init(CURL_GLOBAL_DEFAULT);
}

CurlGitHubClient::~CurlGitHubClient() { curl_global_cleanup(); }

// ── with_retry ────────────────────────────────────────────────────────────────

// static
CurlGitHubClient::Response CurlGitHubClient::with_retry(const std::string& label,
                                                        const std::string& url,
                                                        std::function<Response()> op,
                                                        std::function<void(int)> sleep_fn) {
  // Default sleep implementation: real wall-clock sleep.
  if (!sleep_fn) {
    sleep_fn = [](int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); };
  }

  int delay_ms = kBaseRetryMs;
  for (int attempt = 1; attempt <= kMaxRetries; ++attempt) {
    Response resp;
    bool transport_error = false;
    std::string transport_what;

    try {
      resp = op();
    } catch (const std::exception& e) {
      transport_error = true;
      transport_what = e.what();
    }

    if (transport_error) {
      if (attempt == kMaxRetries) {
        throw std::runtime_error(transport_what);
      }
      std::cerr << "[agamemnon] GitHub " << label << " " << url << " transport error (attempt "
                << attempt << "/" << kMaxRetries << "): " << transport_what << " — retrying in "
                << delay_ms << " ms\n";
      sleep_fn(delay_ms);
      delay_ms *= 2;
      continue;
    }

    if (!is_transient_status(resp.status)) {
      // Success or a non-retryable error (4xx other than 429).
      return resp;
    }

    if (attempt == kMaxRetries) {
      std::cerr << "[agamemnon] GitHub " << label << " " << url << " HTTP " << resp.status
                << " — all retries exhausted\n";
      return resp;
    }

    // Determine sleep duration: honor Retry-After if present, else exponential backoff.
    int sleep_ms = delay_ms;
    if (!resp.retry_after.empty()) {
      try {
        int secs = std::stoi(resp.retry_after);
        if (secs > 0) {
          sleep_ms = secs * 1000;
        }
      } catch (...) {
        // Ignore malformed Retry-After; fall back to backoff.
      }
    }

    std::cerr << "[agamemnon] GitHub " << label << " " << url << " HTTP " << resp.status
              << " (attempt " << attempt << "/" << kMaxRetries << ") — retrying in " << sleep_ms
              << " ms\n";
    sleep_fn(sleep_ms);
    delay_ms *= 2;
  }

  // Unreachable, but satisfies compiler.
  return {};
}

// ── do_get ────────────────────────────────────────────────────────────────────

CurlGitHubClient::Response CurlGitHubClient::do_get(const std::string& url) const {
  return CurlGitHubClient::with_retry("GET", url, [&]() -> Response {
    CURL* curl = curl_easy_init();
    if (!curl) throw std::runtime_error("curl_easy_init failed");

    Response resp;
    struct curl_slist* headers = nullptr;
    std::string auth_header = "Authorization: Bearer " + token_;
    headers = curl_slist_append(headers, "Accept: application/vnd.github+json");
    headers = curl_slist_append(headers, "X-GitHub-Api-Version: 2022-11-28");
    headers = curl_slist_append(headers, auth_header.c_str());
    headers = curl_slist_append(headers, "User-Agent: Agamemnon/1.0");

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp.body);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_callback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &resp.retry_after);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);

    CURLcode rc = curl_easy_perform(curl);
    if (rc == CURLE_OK) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resp.status);

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    if (rc != CURLE_OK)
      throw std::runtime_error(std::string("curl GET failed: ") + curl_easy_strerror(rc));

    return resp;
  });
}

// ── do_post ───────────────────────────────────────────────────────────────────

CurlGitHubClient::Response CurlGitHubClient::do_post(const std::string& url,
                                                     const std::string& payload) const {
  // Creation and GraphQL mutations can commit before their response is lost.
  // Reconcile durable identity at the caller before any subsequent attempt.
  return do_post_once(url, payload);
}

CurlGitHubClient::Response CurlGitHubClient::do_post_once(const std::string& url,
                                                          const std::string& payload) const {
  CURL* curl = curl_easy_init();
  if (!curl) throw std::runtime_error("curl_easy_init failed");

  Response resp;
  struct curl_slist* headers = nullptr;
  std::string auth_header = "Authorization: Bearer " + token_;
  headers = curl_slist_append(headers, "Accept: application/vnd.github+json");
  headers = curl_slist_append(headers, "X-GitHub-Api-Version: 2022-11-28");
  headers = curl_slist_append(headers, auth_header.c_str());
  headers = curl_slist_append(headers, "Content-Type: application/json");
  headers = curl_slist_append(headers, "User-Agent: Agamemnon/1.0");

  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload.c_str());
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_callback);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp.body);
  curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_callback);
  curl_easy_setopt(curl, CURLOPT_HEADERDATA, &resp.retry_after);

  CURLcode rc = curl_easy_perform(curl);
  if (rc == CURLE_OK) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resp.status);

  curl_slist_free_all(headers);
  curl_easy_cleanup(curl);

  if (rc != CURLE_OK)
    throw std::runtime_error(std::string("curl POST failed: ") + curl_easy_strerror(rc));

  return resp;
}

// ── do_patch ──────────────────────────────────────────────────────────────────

CurlGitHubClient::Response CurlGitHubClient::do_patch(const std::string& url,
                                                      const std::string& payload) const {
  return CurlGitHubClient::with_retry("PATCH", url, [&]() -> Response {
    CURL* curl = curl_easy_init();
    if (!curl) throw std::runtime_error("curl_easy_init failed");

    Response resp;
    struct curl_slist* headers = nullptr;
    std::string auth_header = "Authorization: Bearer " + token_;
    headers = curl_slist_append(headers, "Accept: application/vnd.github+json");
    headers = curl_slist_append(headers, "X-GitHub-Api-Version: 2022-11-28");
    headers = curl_slist_append(headers, auth_header.c_str());
    headers = curl_slist_append(headers, "Content-Type: application/json");
    headers = curl_slist_append(headers, "User-Agent: Agamemnon/1.0");

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PATCH");
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp.body);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_callback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &resp.retry_after);

    CURLcode rc = curl_easy_perform(curl);
    if (rc == CURLE_OK) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resp.status);

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    if (rc != CURLE_OK)
      throw std::runtime_error(std::string("curl PATCH failed: ") + curl_easy_strerror(rc));

    return resp;
  });
}

// ── do_put ────────────────────────────────────────────────────────────────────

CurlGitHubClient::Response CurlGitHubClient::do_put(const std::string& url,
                                                    const std::string& payload) const {
  return CurlGitHubClient::with_retry("PUT", url, [&]() -> Response {
    CURL* curl = curl_easy_init();
    if (!curl) throw std::runtime_error("curl_easy_init failed");

    Response resp;
    struct curl_slist* headers = nullptr;
    std::string auth_header = "Authorization: Bearer " + token_;
    headers = curl_slist_append(headers, "Accept: application/vnd.github+json");
    headers = curl_slist_append(headers, "X-GitHub-Api-Version: 2022-11-28");
    headers = curl_slist_append(headers, auth_header.c_str());
    headers = curl_slist_append(headers, "Content-Type: application/json");
    headers = curl_slist_append(headers, "User-Agent: Agamemnon/1.0");

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PUT");
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp.body);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_callback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &resp.retry_after);

    CURLcode rc = curl_easy_perform(curl);
    if (rc == CURLE_OK) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resp.status);

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    if (rc != CURLE_OK)
      throw std::runtime_error(std::string("curl PUT failed: ") + curl_easy_strerror(rc));

    return resp;
  });
}

// ── Public API ────────────────────────────────────────────────────────────────

std::vector<json> CurlGitHubClient::list_issues(std::string_view label) {
  return list_issues_(label, "open");
}

std::vector<json> CurlGitHubClient::list_issues_including_closed(std::string_view label) {
  return list_issues_(label, "all");
}

std::vector<json> CurlGitHubClient::list_issues_(std::string_view label, std::string_view state) {
  std::vector<json> results;
  int page = 1;
  while (true) {
    std::string url = "https://api.github.com/repos/" + repo_ +
                      "/issues?state=" + std::string(state) + "&labels=" + std::string(label) +
                      "&per_page=100&page=" + std::to_string(page);
    Response resp = do_get(url);

    if (resp.status != 200) {
      throw std::runtime_error("GitHub list_issues HTTP " + std::to_string(resp.status));
    }

    json arr;
    try {
      arr = json::parse(resp.body);
    } catch (...) {
      throw std::runtime_error("GitHub list_issues: malformed JSON response");
    }

    if (!arr.is_array()) throw std::runtime_error("GitHub list_issues: expected array");
    if (arr.empty()) break;

    for (auto& issue : arr) results.push_back(issue);

    if (static_cast<int>(arr.size()) < 100) break;
    ++page;
  }
  return results;
}

json CurlGitHubClient::graphql(const std::string& query, const json& variables) {
  const auto response = do_post("https://api.github.com/graphql",
                                json{{"query", query}, {"variables", variables}}.dump());
  if (response.status != 200) throw std::runtime_error("GitHub GraphQL transport failed");
  const auto document = json::parse(response.body, nullptr, false);
  if (!document.is_object() || !document.contains("data") || !document["data"].is_object() ||
      (document.contains("errors") && !document["errors"].empty()))
    throw std::runtime_error("GitHub GraphQL response was not acknowledged");
  return document["data"];
}

std::string CurlGitHubClient::create_issue(std::string_view title, std::string_view body,
                                           std::string_view label) {
  std::string url = "https://api.github.com/repos/" + repo_ + "/issues";
  json payload = {{"title", std::string(title)},
                  {"body", std::string(body)},
                  {"labels", json::array({std::string(label)})}};

  Response resp = do_post(url, payload.dump());
  if (resp.status != 201) {
    throw std::runtime_error("GitHub create_issue HTTP " + std::to_string(resp.status));
  }

  try {
    auto result = json::parse(resp.body);
    int number = result.at("number").get<int>();
    if (number <= 0) throw std::runtime_error("invalid issue number");
    return std::to_string(number);
  } catch (...) {
    throw std::runtime_error("GitHub create_issue: malformed response");
  }
}

void CurlGitHubClient::update_issue_body(std::string_view issue_number, std::string_view body) {
  std::string url =
      "https://api.github.com/repos/" + repo_ + "/issues/" + std::string(issue_number);
  json payload = {{"body", std::string(body)}};

  Response resp = do_patch(url, payload.dump());
  if (resp.status != 200) {
    throw std::runtime_error("GitHub update_issue_body HTTP " + std::to_string(resp.status));
  }
}

void CurlGitHubClient::close_issue(std::string_view issue_number) {
  std::string url =
      "https://api.github.com/repos/" + repo_ + "/issues/" + std::string(issue_number);
  json payload = {{"state", "closed"}};

  Response resp = do_patch(url, payload.dump());
  if (resp.status != 200) {
    throw std::runtime_error("GitHub close_issue HTTP " + std::to_string(resp.status));
  }
}

std::vector<std::string> CurlGitHubClient::apply_issue_labels(const std::string& repository,
                                                              int issue,
                                                              const std::string& state_label,
                                                              bool clarification) {
  if (issue <= 0 || !state_label.starts_with("state:"))
    throw std::invalid_argument("invalid label projection request");
  validate_github_repository_slug(repository);
  const std::string base =
      "https://api.github.com/repos/" + repository + "/issues/" + std::to_string(issue) + "/labels";
  auto read_labels = [&]() {
    Response response = do_get(base + "?per_page=100");
    if (response.status != 200)
      throw std::runtime_error("GitHub list issue labels HTTP " + std::to_string(response.status));
    json parsed;
    try {
      parsed = json::parse(response.body);
    } catch (...) {
      throw std::runtime_error("GitHub list issue labels: malformed JSON response");
    }
    if (!parsed.is_array()) throw std::runtime_error("GitHub list issue labels: expected array");
    std::vector<std::string> names;
    for (const auto& label : parsed) {
      if (!label.is_object() || !label.contains("name") || !label["name"].is_string())
        throw std::runtime_error("GitHub list issue labels: malformed label");
      names.push_back(label["name"].get<std::string>());
    }
    return names;
  };

  std::vector<std::string> desired;
  for (const auto& label : read_labels()) {
    if (label.starts_with("state:") || label == "attention:clarification") continue;
    if (std::find(desired.begin(), desired.end(), label) == desired.end()) desired.push_back(label);
  }
  desired.push_back(state_label);
  if (clarification) desired.push_back("attention:clarification");

  Response put = do_put(base, json{{"labels", desired}}.dump());
  if (put.status != 200)
    throw std::runtime_error("GitHub replace issue labels HTTP " + std::to_string(put.status));

  const auto readback = read_labels();
  int state_count = 0;
  bool has_state = false;
  bool has_clarification = false;
  for (const auto& label : readback) {
    if (label.starts_with("state:")) {
      ++state_count;
      if (label == state_label) has_state = true;
    }
    if (label == "attention:clarification") has_clarification = true;
  }
  if (!has_state || state_count != 1 || has_clarification != clarification)
    throw std::runtime_error("GitHub issue label readback mismatch");
  return readback;
}

FactoryIssueReadback CurlGitHubClient::factory_issue_readback(const std::string& repository,
                                                              int issue) {
  if (repository.empty() || issue <= 0)
    throw std::invalid_argument("invalid GitHub issue readback request");
  validate_github_repository_slug(repository);

  const std::string url =
      "https://api.github.com/repos/" + repository + "/issues/" + std::to_string(issue);
  const Response response = do_get(url);
  if (response.status != 200)
    throw std::runtime_error("GitHub issue readback HTTP " + std::to_string(response.status));
  json parsed;
  try {
    parsed = json::parse(response.body);
  } catch (...) {
    throw std::runtime_error("GitHub issue readback: malformed JSON response");
  }
  if (!parsed.is_object() || !parsed.contains("state") || !parsed["state"].is_string() ||
      !parsed.contains("assignees") || !parsed["assignees"].is_array() ||
      !parsed.contains("labels") || !parsed["labels"].is_array())
    throw std::runtime_error("GitHub issue readback: incomplete response");

  FactoryIssueReadback readback;
  readback.state = parsed["state"].get<std::string>();
  for (const auto& assignee : parsed["assignees"]) {
    if (!assignee.is_object() || !assignee.contains("login") || !assignee["login"].is_string())
      throw std::runtime_error("GitHub issue readback: malformed assignee");
    readback.assignees.push_back(assignee["login"].get<std::string>());
  }
  for (const auto& label : parsed["labels"]) {
    if (!label.is_object() || !label.contains("name") || !label["name"].is_string())
      throw std::runtime_error("GitHub issue readback: malformed label");
    readback.labels.push_back(label["name"].get<std::string>());
  }
  return readback;
}

std::vector<FactoryIntakeIssue> CurlGitHubClient::list_factory_issues(
    const std::string& repository) {
  validate_github_repository_slug(repository);
  std::vector<FactoryIntakeIssue> results;
  int page = 1;
  while (true) {
    const std::string url = "https://api.github.com/repos/" + repository +
                            "/issues?state=open&per_page=100&page=" + std::to_string(page);
    const Response response = do_get(url);
    if (response.status != 200)
      throw std::runtime_error("GitHub list_factory_issues HTTP " +
                               std::to_string(response.status));
    json parsed;
    try {
      parsed = json::parse(response.body);
    } catch (...) {
      throw std::runtime_error("GitHub list_factory_issues: malformed JSON response");
    }
    if (!parsed.is_array()) throw std::runtime_error("GitHub list_factory_issues: expected array");
    if (parsed.empty()) break;
    for (const auto& item : parsed) {
      if (!item.is_object()) throw std::runtime_error("GitHub list_factory_issues: malformed item");
      if (item.contains("pull_request")) continue;
      if (!item.contains("number") || !item["number"].is_number_integer() ||
          item["number"].get<int>() <= 0)
        throw std::runtime_error("GitHub list_factory_issues: malformed issue number");
      FactoryIntakeIssue issue;
      issue.issue = item["number"].get<int>();
      issue.state = "open";
      if (item.contains("state")) {
        if (!item["state"].is_string())
          throw std::runtime_error("GitHub list_factory_issues: malformed issue state");
        issue.state = item["state"].get<std::string>();
      }
      if (item.contains("labels")) {
        if (!item["labels"].is_array())
          throw std::runtime_error("GitHub list_factory_issues: malformed labels");
        for (const auto& label : item["labels"]) {
          if (!label.is_object() || !label.contains("name") || !label["name"].is_string())
            throw std::runtime_error("GitHub list_factory_issues: malformed label");
          issue.labels.push_back(label["name"].get<std::string>());
        }
      }
      if (item.contains("assignees")) {
        if (!item["assignees"].is_array())
          throw std::runtime_error("GitHub list_factory_issues: malformed assignees");
        for (const auto& assignee : item["assignees"]) {
          if (!assignee.is_object() || !assignee.contains("login") ||
              !assignee["login"].is_string())
            throw std::runtime_error("GitHub list_factory_issues: malformed assignee");
          issue.assignees.push_back(assignee["login"].get<std::string>());
        }
      }
      results.push_back(std::move(issue));
    }
    if (parsed.size() < 100) break;
    ++page;
  }
  return results;
}

FactoryPullRequestHead CurlGitHubClient::factory_pull_request_head(const std::string& repository,
                                                                   int pull_request) {
  validate_github_repository_slug(repository);
  if (pull_request <= 0)
    throw std::invalid_argument("invalid GitHub pull request readback request");
  const std::string url =
      "https://api.github.com/repos/" + repository + "/pulls/" + std::to_string(pull_request);
  const Response response = do_get(url);
  if (response.status != 200)
    throw std::runtime_error("GitHub factory_pull_request_head HTTP " +
                             std::to_string(response.status));
  json parsed;
  try {
    parsed = json::parse(response.body);
  } catch (...) {
    throw std::runtime_error("GitHub factory_pull_request_head: malformed JSON response");
  }
  if (!parsed.is_object() || !parsed.contains("head") || !parsed["head"].is_object() ||
      !parsed["head"].contains("sha") || !parsed["head"]["sha"].is_string() ||
      !parsed.contains("base") || !parsed["base"].is_object() || !parsed["base"].contains("ref") ||
      !parsed["base"]["ref"].is_string() || !parsed["base"].contains("sha") ||
      !parsed["base"]["sha"].is_string())
    throw std::runtime_error("GitHub factory_pull_request_head: incomplete response");
  FactoryPullRequestHead readback;
  readback.number = pull_request;
  readback.head_sha = parsed["head"]["sha"].get<std::string>();
  readback.base_ref = parsed["base"]["ref"].get<std::string>();
  readback.base_sha = parsed["base"]["sha"].get<std::string>();
  if (parsed.contains("state") && parsed["state"].is_string())
    readback.state = parsed["state"].get<std::string>();
  if (readback.head_sha.empty() || readback.base_ref.empty() || readback.base_sha.empty())
    throw std::runtime_error("GitHub factory_pull_request_head: incomplete response");
  return readback;
}

std::string CurlGitHubClient::ensure_factory_issue_comment(const std::string& repository, int issue,
                                                           const std::string& marker,
                                                           const std::string& body) {
  validate_github_repository_slug(repository);
  if (issue <= 0 || marker.empty() || body.empty())
    throw std::invalid_argument("invalid GitHub issue comment request");
  const std::string comments_url = "https://api.github.com/repos/" + repository + "/issues/" +
                                   std::to_string(issue) + "/comments";
  int page = 1;
  while (true) {
    const Response response = do_get(comments_url + "?per_page=100&page=" + std::to_string(page));
    if (response.status != 200)
      throw std::runtime_error("GitHub ensure_factory_issue_comment HTTP " +
                               std::to_string(response.status));
    json parsed;
    try {
      parsed = json::parse(response.body);
    } catch (...) {
      throw std::runtime_error("GitHub ensure_factory_issue_comment: malformed JSON response");
    }
    if (!parsed.is_array())
      throw std::runtime_error("GitHub ensure_factory_issue_comment: expected array");
    if (parsed.empty()) break;
    for (const auto& item : parsed) {
      if (!item.is_object() || !item.contains("id") || !item["id"].is_number_integer() ||
          item["id"].get<long long>() <= 0 || !item.contains("body") || !item["body"].is_string())
        throw std::runtime_error("GitHub ensure_factory_issue_comment: malformed comment");
      if (item["body"].get<std::string>().find(marker) != std::string::npos)
        return std::to_string(item["id"].get<long long>());
    }
    if (parsed.size() < 100) break;
    ++page;
  }
  const Response created = do_post(comments_url, json{{"body", body}}.dump());
  if (created.status != 201)
    throw std::runtime_error("GitHub ensure_factory_issue_comment HTTP " +
                             std::to_string(created.status));
  json parsed;
  try {
    parsed = json::parse(created.body);
  } catch (...) {
    throw std::runtime_error("GitHub ensure_factory_issue_comment: malformed response");
  }
  if (!parsed.is_object() || !parsed.contains("id") || !parsed["id"].is_number_integer() ||
      parsed["id"].get<long long>() <= 0)
    throw std::runtime_error("GitHub ensure_factory_issue_comment: malformed response");
  return std::to_string(parsed["id"].get<long long>());
}

int CurlGitHubClient::ensure_factory_child_issue(const std::string& repository,
                                                 const std::string& marker,
                                                 const std::string& title, const std::string& body,
                                                 const std::string& state_label,
                                                 const std::string& assignee) {
  validate_github_repository_slug(repository);
  if (marker.empty() || title.empty() || body.empty() || state_label != "state:needs-plan" ||
      assignee.empty())
    throw std::invalid_argument("invalid GitHub child issue request");
  const std::string issues_url = "https://api.github.com/repos/" + repository + "/issues";
  int page = 1;
  while (true) {
    const Response response =
        do_get(issues_url + "?state=all&labels=agamemnon-factory-child&per_page=100&page=" +
               std::to_string(page));
    if (response.status != 200)
      throw std::runtime_error("GitHub ensure_factory_child_issue HTTP " +
                               std::to_string(response.status));
    json parsed;
    try {
      parsed = json::parse(response.body);
    } catch (...) {
      throw std::runtime_error("GitHub ensure_factory_child_issue: malformed JSON response");
    }
    if (!parsed.is_array())
      throw std::runtime_error("GitHub ensure_factory_child_issue: expected array");
    if (parsed.empty()) break;
    for (const auto& item : parsed) {
      if (!item.is_object() || !item.contains("number") || !item["number"].is_number_integer() ||
          item["number"].get<int>() <= 0 || !item.contains("body") || !item["body"].is_string())
        throw std::runtime_error("GitHub ensure_factory_child_issue: malformed issue");
      if (item.contains("pull_request")) continue;
      if (item["body"].get<std::string>().find(marker) != std::string::npos)
        return item["number"].get<int>();
    }
    if (parsed.size() < 100) break;
    ++page;
  }
  const json payload = {{"title", title},
                        {"body", body},
                        {"labels", json::array({state_label, "agamemnon-factory-child"})},
                        {"assignees", json::array({assignee})}};
  const Response created = do_post(issues_url, payload.dump());
  if (created.status != 201)
    throw std::runtime_error("GitHub ensure_factory_child_issue HTTP " +
                             std::to_string(created.status));
  json parsed;
  try {
    parsed = json::parse(created.body);
  } catch (...) {
    throw std::runtime_error("GitHub ensure_factory_child_issue: malformed response");
  }
  if (!parsed.is_object() || !parsed.contains("number") || !parsed["number"].is_number_integer() ||
      parsed["number"].get<int>() <= 0)
    throw std::runtime_error("GitHub ensure_factory_child_issue: malformed response");
  return parsed["number"].get<int>();
}

MergeGateReadback CurlGitHubClient::factory_merge_gate_readback(const std::string& repository,
                                                                int pull_request,
                                                                const std::string& head_sha) {
  // Reject malformed repository and PR inputs before making GitHub requests.
  if (repository.empty() || pull_request <= 0)
    throw std::invalid_argument("invalid GitHub merge gate readback request");
  const auto slash = repository.find('/');
  auto valid_part = [](std::string_view part) {
    return !part.empty() && part.size() <= 100 && part != "." && part != ".." &&
           std::all_of(part.begin(), part.end(), [](unsigned char c) {
             return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                    c == '-' || c == '_' || c == '.';
           });
  };
  if (slash == std::string::npos || repository.find('/', slash + 1) != std::string::npos ||
      !valid_part(repository.substr(0, slash)) || !valid_part(repository.substr(slash + 1)))
    throw std::invalid_argument("invalid GitHub merge gate repository");

  const std::string owner = repository.substr(0, slash);
  const std::string name = repository.substr(slash + 1);
  const std::string query = R"graphql(
query($owner: String!, $name: String!, $number: Int!) {
  repository(owner: $owner, name: $name) {
    pullRequest(number: $number) {
      merged
      state
      headRefOid
      baseRefName
      baseRefOid
      mergeCommit { oid }
      author { login }
      reviewThreads(first: 100) {
        pageInfo { hasNextPage }
        nodes { isResolved }
      }
      reviews(last: 100) {
        pageInfo { hasNextPage }
        nodes { state author { login } commit { oid } }
      }
      commits(last: 1) {
        nodes {
          commit {
            oid
            signature { isValid }
            statusCheckRollup {
              contexts(first: 100) {
                pageInfo { hasNextPage }
                nodes {
                  __typename
                  ... on CheckRun { name status conclusion }
                  ... on StatusContext { context state }
                }
              }
            }
          }
        }
      }
    }
  }
}
)graphql";
  // Fetch the PR snapshot: head, review threads, reviews, and status rollup.
  const auto data = graphql(query, {{"owner", owner}, {"name", name}, {"number", pull_request}});
  auto str = [](const json& object, const char* key) -> std::string {
    if (object.is_object() && object.contains(key) && object[key].is_string())
      return object[key].get<std::string>();
    return {};
  };
  auto boolean = [](const json& object, const char* key) -> bool {
    return object.is_object() && object.contains(key) && object[key].is_boolean() &&
           object[key].get<bool>();
  };
  auto integer = [](const json& object, const char* key) -> int {
    if (object.is_object() && object.contains(key) && object[key].is_number_integer())
      return object[key].get<int>();
    return 0;
  };
  auto parse_json = [](const Response& response, const char* what) {
    try {
      return json::parse(response.body);
    } catch (...) {
      throw std::runtime_error(std::string("GitHub ") + what + " malformed JSON response");
    }
  };

  if (!data.is_object() || !data.contains("repository") || !data["repository"].is_object())
    throw std::runtime_error("GitHub merge gate readback missing repository");
  const auto& repo_data = data["repository"];
  if (!repo_data.contains("pullRequest") || !repo_data["pullRequest"].is_object())
    throw std::runtime_error("GitHub merge gate readback missing pull request");
  const auto& pr = repo_data["pullRequest"];
  // Bind the snapshot to the reviewed head and reject incomplete identity.
  MergeGateReadback result;
  result.head_sha = str(pr, "headRefOid");
  result.state = str(pr, "state");
  result.base_ref = str(pr, "baseRefName");
  result.base_sha = str(pr, "baseRefOid");
  result.merged = boolean(pr, "merged");
  if (pr.contains("mergeCommit") && pr["mergeCommit"].is_object())
    result.merge_commit_sha = str(pr["mergeCommit"], "oid");
  if (result.head_sha.empty() || result.base_ref.empty() || result.base_sha.empty())
    throw std::runtime_error("GitHub merge gate readback missing head, base ref, or base SHA");
  if (!head_sha.empty() && result.head_sha != head_sha)
    throw std::runtime_error("GitHub merge gate readback head mismatch");

  // Count unresolved review threads and detect truncated pagination.
  if (!pr.contains("reviewThreads") || !pr["reviewThreads"].is_object())
    throw std::runtime_error("GitHub merge gate readback missing review threads");
  const auto& threads = pr["reviewThreads"];
  result.review_threads_complete = false;
  if (threads.contains("pageInfo") && threads["pageInfo"].is_object())
    result.review_threads_complete = !boolean(threads["pageInfo"], "hasNextPage");
  if (threads.contains("nodes") && threads["nodes"].is_array()) {
    for (const auto& thread : threads["nodes"]) {
      if (!thread.is_object() || !thread.contains("isResolved") ||
          !thread["isResolved"].is_boolean())
        throw std::runtime_error("GitHub merge gate readback malformed review thread");
      if (!thread["isResolved"].get<bool>()) ++result.unresolved_review_threads;
    }
  } else {
    throw std::runtime_error("GitHub merge gate readback missing review thread nodes");
  }

  // The last commit must match the advertised PR head and its signature.
  if (!pr.contains("commits") || !pr["commits"].is_object())
    throw std::runtime_error("GitHub merge gate readback missing commits");
  const auto& commits = pr["commits"];
  if (!commits.contains("nodes") || !commits["nodes"].is_array() || commits["nodes"].empty())
    throw std::runtime_error("GitHub merge gate readback missing head commit");
  const auto& last_commit_node = commits["nodes"].back();
  if (!last_commit_node.is_object() || !last_commit_node.contains("commit") ||
      !last_commit_node["commit"].is_object())
    throw std::runtime_error("GitHub merge gate readback malformed head commit");
  const auto& commit = last_commit_node["commit"];
  const auto commit_oid = str(commit, "oid");
  if (commit_oid != result.head_sha)
    throw std::runtime_error("GitHub merge gate readback head commit mismatch");
  if (commit.contains("signature") && commit["signature"].is_object())
    result.signature_valid = boolean(commit["signature"], "isValid");
  // Normalize check runs and status contexts into one check model.
  if (commit.contains("statusCheckRollup") && !commit["statusCheckRollup"].is_null()) {
    if (!commit["statusCheckRollup"].is_object())
      throw std::runtime_error("GitHub merge gate readback malformed status checks");
    const auto& rollup = commit["statusCheckRollup"];
    if (!rollup.contains("contexts") || !rollup["contexts"].is_object())
      throw std::runtime_error("GitHub merge gate readback missing status contexts");
    const auto& contexts = rollup["contexts"];
    result.checks_complete = contexts.contains("pageInfo") && contexts["pageInfo"].is_object() &&
                             !boolean(contexts["pageInfo"], "hasNextPage");
    if (!contexts.contains("nodes") || !contexts["nodes"].is_array())
      throw std::runtime_error("GitHub merge gate readback missing status context nodes");
    for (const auto& node : contexts["nodes"]) {
      if (!node.is_object()) continue;
      MergeGateCheck check;
      const auto kind = str(node, "__typename");
      if (kind == "CheckRun") {
        check.name = str(node, "name");
        check.status = str(node, "status");
        check.conclusion = str(node, "conclusion");
      } else if (kind == "StatusContext") {
        check.name = str(node, "context");
        const auto state = str(node, "state");
        if (state == "PENDING") {
          check.status = "IN_PROGRESS";
          check.conclusion = "PENDING";
        } else if (state == "SUCCESS") {
          check.status = "COMPLETED";
          check.conclusion = "SUCCESS";
        } else {
          check.status = "COMPLETED";
          check.conclusion = state.empty() ? "FAILURE" : state;
        }
      } else {
        continue;
      }
      result.checks.push_back(std::move(check));
    }
  }

  // Keep only the latest review from each non-author reviewer.
  const std::string pr_author = pr.contains("author") && pr["author"].is_object()
                                    ? str(pr["author"], "login")
                                    : std::string{};
  std::unordered_map<std::string, std::string> latest_review_state;
  std::unordered_map<std::string, std::string> latest_review_commit;
  if (pr.contains("reviews") && pr["reviews"].is_object()) {
    const auto& reviews = pr["reviews"];
    result.reviews_complete = reviews.contains("pageInfo") && reviews["pageInfo"].is_object() &&
                              !boolean(reviews["pageInfo"], "hasNextPage");
    if (reviews.contains("nodes") && reviews["nodes"].is_array()) {
      for (const auto& review : reviews["nodes"]) {
        if (!review.is_object()) continue;
        const auto author = review.contains("author") && review["author"].is_object()
                                ? str(review["author"], "login")
                                : std::string{};
        if (author.empty() || author == pr_author) continue;
        latest_review_state[author] = str(review, "state");
        latest_review_commit[author] = review.contains("commit") && review["commit"].is_object()
                                           ? str(review["commit"], "oid")
                                           : std::string{};
      }
    }
  } else {
    result.reviews_complete = false;
  }

  auto encode_segment = [](const std::string& value) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : value) {
      if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
          c == '_' || c == '.' || c == '~') {
        out.push_back(static_cast<char>(c));
      } else {
        out.push_back('%');
        out.push_back(kHex[c >> 4]);
        out.push_back(kHex[c & 0x0F]);
      }
    }
    return out;
  };
  const std::string repo_base = "https://api.github.com/repos/" + repository;
  const std::string encoded_branch = encode_segment(result.base_ref);
  auto read_optional = [&](const std::string& url, const char* what) -> std::optional<json> {
    const auto response = do_get(url);
    if (response.status == 404) return std::nullopt;
    if (response.status != 200)
      throw std::runtime_error(std::string("GitHub ") + what + " HTTP " +
                               std::to_string(response.status));
    return parse_json(response, what);
  };

  // Combine repository rulesets with classic branch protection.
  std::vector<std::string> required_checks;
  auto add_required_check = [&](const std::string& context) {
    if (context.empty()) return;
    if (std::find(required_checks.begin(), required_checks.end(), context) == required_checks.end())
      required_checks.push_back(context);
  };
  bool required_signatures = false;
  bool requires_merge_queue = false;
  bool dismiss_stale_reviews = false;
  int required_reviews = 0;
  const auto branch_rules =
      read_optional(repo_base + "/rules/branches/" + encoded_branch, "branch rules");
  if (branch_rules) {
    if (!branch_rules->is_array())
      throw std::runtime_error("GitHub branch rules response was not an array");
    for (const auto& rule : *branch_rules) {
      if (!rule.is_object()) continue;
      const auto type = str(rule, "type");
      const json parameters = rule.contains("parameters") && rule["parameters"].is_object()
                                  ? rule["parameters"]
                                  : json::object();
      if (type == "required_status_checks") {
        if (parameters.contains("required_status_checks") &&
            parameters["required_status_checks"].is_array()) {
          for (const auto& entry : parameters["required_status_checks"])
            add_required_check(str(entry, "context"));
        }
      } else if (type == "required_signatures") {
        required_signatures = true;
      } else if (type == "merge_queue") {
        requires_merge_queue = true;
      } else if (type == "pull_request") {
        required_reviews =
            std::max(required_reviews, integer(parameters, "required_approving_review_count"));
        dismiss_stale_reviews =
            dismiss_stale_reviews || boolean(parameters, "dismiss_stale_reviews_on_push");
      }
    }
  }
  const auto protection =
      read_optional(repo_base + "/branches/" + encoded_branch + "/protection", "branch protection");
  if (protection) {
    if (!protection->is_object())
      throw std::runtime_error("GitHub branch protection response was not an object");
    if (protection->contains("required_status_checks") &&
        (*protection)["required_status_checks"].is_object()) {
      const auto& checks = (*protection)["required_status_checks"];
      if (checks.contains("contexts") && checks["contexts"].is_array()) {
        for (const auto& context : checks["contexts"])
          if (context.is_string()) add_required_check(context.get<std::string>());
      }
      if (checks.contains("checks") && checks["checks"].is_array()) {
        for (const auto& entry : checks["checks"]) add_required_check(str(entry, "context"));
      }
    }
    if (protection->contains("required_pull_request_reviews") &&
        (*protection)["required_pull_request_reviews"].is_object()) {
      const auto& reviews = (*protection)["required_pull_request_reviews"];
      required_reviews =
          std::max(required_reviews, integer(reviews, "required_approving_review_count"));
      dismiss_stale_reviews = dismiss_stale_reviews || boolean(reviews, "dismiss_stale_reviews");
    }
    if (protection->contains("required_signatures") &&
        (*protection)["required_signatures"].is_object())
      required_signatures =
          required_signatures || boolean((*protection)["required_signatures"], "enabled");
  }
  result.required_signatures = required_signatures;
  result.requires_merge_queue = requires_merge_queue;
  result.required_approving_reviews = required_reviews;
  result.required_checks = std::move(required_checks);
  for (const auto& [author, state] : latest_review_state) {
    if (state != "APPROVED") continue;
    if (dismiss_stale_reviews && latest_review_commit[author] != result.head_sha) continue;
    ++result.approving_reviews;
  }

  // Derive merge-queue use and auto-merge ownership from issue events.
  bool added_to_queue = false;
  bool removed_from_queue = false;
  bool auto_merge_enabled = false;
  std::string auto_merge_actor;
  for (int page = 1;; ++page) {
    if (page > 10) throw std::runtime_error("GitHub merge gate events truncated");
    const auto response = do_get(repo_base + "/issues/" + std::to_string(pull_request) +
                                 "/events?per_page=100&page=" + std::to_string(page));
    if (response.status != 200)
      throw std::runtime_error("GitHub merge gate events HTTP " + std::to_string(response.status));
    const auto events = parse_json(response, "merge gate events");
    if (!events.is_array())
      throw std::runtime_error("GitHub merge gate events response was not an array");
    for (const auto& event : events) {
      if (!event.is_object()) continue;
      const auto type = str(event, "event");
      const auto actor = event.contains("actor") && event["actor"].is_object()
                             ? str(event["actor"], "login")
                             : std::string{};
      if (type == "added_to_merge_queue") {
        added_to_queue = true;
      } else if (type == "removed_from_merge_queue") {
        if (added_to_queue) removed_from_queue = true;
      } else if (type == "auto_merge_enabled") {
        auto_merge_enabled = true;
        auto_merge_actor = actor;
      } else if (type == "auto_merge_disabled") {
        auto_merge_enabled = false;
        auto_merge_actor.clear();
      }
    }
    if (events.size() < 100) break;
  }
  result.merge_queue_used = added_to_queue && removed_from_queue;
  result.auto_merge_enabled = auto_merge_enabled;
  result.auto_merge_actor = auto_merge_actor;

  // Read back actual PR files so deterministic merge-risk classification does
  // not depend on caller-supplied paths. Reject malformed or truncated data.
  const bool valid_head =
      result.head_sha.size() >= 7 && result.head_sha.size() <= 64 &&
      std::all_of(result.head_sha.begin(), result.head_sha.end(),
                  [](unsigned char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
  if (!valid_head) throw std::runtime_error("GitHub merge gate readback invalid head SHA");
  for (int page = 1;; ++page) {
    if (page > 42) throw std::runtime_error("GitHub merge gate changed files truncated");
    const auto response = do_get(repo_base + "/pulls/" + std::to_string(pull_request) +
                                 "/files?per_page=100&page=" + std::to_string(page));
    if (response.status != 200)
      throw std::runtime_error("GitHub merge gate changed files HTTP " +
                               std::to_string(response.status));
    const auto files = parse_json(response, "merge gate changed files");
    if (!files.is_array())
      throw std::runtime_error("GitHub merge gate readback malformed changed files");
    for (const auto& file : files) {
      if (!file.is_object() || !file.contains("filename") || !file["filename"].is_string())
        throw std::runtime_error("GitHub merge gate readback malformed changed file");
      const auto filename = file["filename"].get<std::string>();
      if (filename.empty() || filename.size() > 4096)
        throw std::runtime_error("GitHub merge gate readback malformed changed file");
      result.changed_paths.push_back(filename);
      if (file.contains("previous_filename") && !file["previous_filename"].is_null()) {
        if (!file["previous_filename"].is_string())
          throw std::runtime_error("GitHub merge gate readback malformed previous filename");
        const auto previous = file["previous_filename"].get<std::string>();
        if (previous.empty() || previous.size() > 4096)
          throw std::runtime_error("GitHub merge gate readback malformed previous filename");
        result.changed_paths.push_back(previous);
      }
    }
    if (files.size() < 100) break;
  }

  // Derive submodule paths from the head .gitmodules so gitlink-only changes
  // are always classified as protected.
  auto trim = [](const std::string& value) {
    const auto first = value.find_first_not_of(" \t");
    if (first == std::string::npos) return std::string{};
    const auto last = value.find_last_not_of(" \t");
    return value.substr(first, last - first + 1);
  };
  const auto gitmodules =
      do_get(repo_base + "/contents/.gitmodules?ref=" + encode_segment(result.head_sha));
  if (gitmodules.status == 200) {
    const auto content = parse_json(gitmodules, "merge gate gitmodules");
    if (!content.is_object() || !content.contains("encoding") || content["encoding"] != "base64" ||
        !content.contains("content") || !content["content"].is_string())
      throw std::runtime_error("GitHub merge gate readback malformed gitmodules");
    std::string text;
    try {
      text = base64_decode(content["content"].get<std::string>());
    } catch (const std::exception&) {
      throw std::runtime_error("GitHub merge gate readback malformed gitmodules content");
    }
    std::size_t offset = 0;
    while (offset < text.size()) {
      const auto newline = text.find('\n', offset);
      auto line =
          text.substr(offset, newline == std::string::npos ? std::string::npos : newline - offset);
      if (!line.empty() && line.back() == '\r') line.pop_back();
      line = trim(line);
      if (!line.empty() && line.front() != '#' && line.front() != ';' && line.front() != '[') {
        const auto eq = line.find('=');
        if (eq == std::string::npos) {
          const auto key = trim(line);
          if (key == "path")
            throw std::runtime_error("GitHub merge gate readback malformed gitmodules path");
        } else {
          const auto key = trim(line.substr(0, eq));
          if (key == "path") {
            auto value = trim(line.substr(eq + 1));
            if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
              value = value.substr(1, value.size() - 2);
              if (value.find('"') != std::string::npos || value.find('\\') != std::string::npos)
                throw std::runtime_error("GitHub merge gate readback malformed gitmodules path");
            } else if (value.find('"') != std::string::npos ||
                       value.find('\\') != std::string::npos) {
              throw std::runtime_error("GitHub merge gate readback malformed gitmodules path");
            }
            bool valid = !value.empty() && value.size() <= 4096 && value.front() != '/' &&
                         value.find('\0') == std::string::npos;
            std::size_t start = 0;
            while (valid) {
              const auto next = value.find('/', start);
              const auto segment =
                  value.substr(start, next == std::string::npos ? std::string::npos : next - start);
              if (segment.empty() || segment == "." || segment == "..") valid = false;
              if (next == std::string::npos) break;
              start = next + 1;
            }
            if (!valid)
              throw std::runtime_error("GitHub merge gate readback malformed gitmodules path");
            result.protected_paths.push_back(value);
          }
        }
      }
      if (newline == std::string::npos) break;
      offset = newline + 1;
    }
  } else if (gitmodules.status != 404) {
    throw std::runtime_error("GitHub merge gate gitmodules HTTP " +
                             std::to_string(gitmodules.status));
  }
  return result;
}

}  // namespace agamemnon

namespace agamemnon {
namespace {
constexpr std::size_t import_response_limit = 8 * 1024 * 1024;
constexpr std::size_t import_total_limit = 144 * 1024 * 1024;
constexpr std::size_t import_record_limit = 512 * 1024;
constexpr std::size_t fence_limit = 16 * 1024;

void require_import(bool condition) {
  if (!condition) throw std::runtime_error("GitHub import unavailable or uncertain");
}

bool lower_hex(std::string_view text, std::size_t size) {
  return text.size() == size && std::all_of(text.begin(), text.end(), [](unsigned char c) {
           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
         });
}

bool repository_part(std::string_view text) {
  return !text.empty() && text.size() <= 100 && text != "." && text != ".." &&
         std::all_of(text.begin(), text.end(), [](unsigned char c) {
           return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '-' || c == '_' || c == '.';
         });
}

void require_repository(const std::string& repository) {
  const auto slash = repository.find('/');
  require_import(slash != std::string::npos &&
                 repository_part(std::string_view(repository).substr(0, slash)) &&
                 repository_part(std::string_view(repository).substr(slash + 1)));
}

void require_branch(const std::string& branch) {
  require_import(!branch.empty() && branch.size() <= 255 && branch.find("..") == std::string::npos);
  std::size_t start = 0;
  do {
    const auto end = branch.find('/', start);
    const auto part =
        std::string_view(branch).substr(start, end == std::string::npos ? end : end - start);
    require_import(repository_part(part) && part.front() != '.' && part.back() != '.' &&
                   !part.ends_with(".lock"));
    if (end == std::string::npos) break;
    start = end + 1;
  } while (true);
}

void require_fence(const std::string& branch, const std::string& key) {
  require_import(lower_hex(key, 64));
  require_branch(branch);
}

std::string url_segment(std::string_view text) {
  const char* hex = "0123456789ABCDEF";
  std::string result;
  for (unsigned char c : text) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
        c == '_' || c == '.')
      result += c;
    else {
      result += '%';
      result += hex[c >> 4];
      result += hex[c & 15];
    }
  }
  return result;
}

json import_json(const std::string& body, ImportContext& context) {
  context.checkpoint();
  std::vector<std::set<std::string>> keys;
  try {
    auto result = json::parse(body, [&](int depth, json::parse_event_t event, json& value) {
      context.checkpoint();
      require_import(depth <= 64);
      if (event == json::parse_event_t::object_start) keys.emplace_back();
      if (event == json::parse_event_t::key)
        require_import(keys.back().insert(value.get<std::string>()).second);
      if (event == json::parse_event_t::object_end) keys.pop_back();
      return true;
    });
    context.checkpoint();
    return result;
  } catch (...) {
    throw std::runtime_error("GitHub import response invalid");
  }
}

std::string base64_encode(const std::string& body) {
  std::string result(4 * ((body.size() + 2) / 3), '\0');
  EVP_EncodeBlock(reinterpret_cast<unsigned char*>(result.data()),
                  reinterpret_cast<const unsigned char*>(body.data()),
                  static_cast<int>(body.size()));
  return result;
}

std::string base64_decode(const std::string& body) {
  // GitHub wraps base64 in line breaks. No other non-alphabet bytes are accepted.
  require_import(body.size() <= 2 * fence_limit);
  std::string compact;
  for (char c : body)
    if (c != '\n' && c != '\r') compact += c;
  require_import(!compact.empty() && compact.size() % 4 == 0 &&
                 compact.size() <= 4 * ((fence_limit + 2) / 3));
  std::string result(compact.size() / 4 * 3, '\0');
  const auto count =
      EVP_DecodeBlock(reinterpret_cast<unsigned char*>(result.data()),
                      reinterpret_cast<const unsigned char*>(compact.data()), compact.size());
  require_import(count >= 0);
  const auto padding = compact.ends_with("==") ? 2 : compact.ends_with("=") ? 1 : 0;
  require_import(count >= padding);
  result.resize(count - padding);
  require_import(result.size() <= fence_limit && base64_encode(result) == compact);
  return result;
}

struct ImportTransfer {
  ImportContext& context;
  std::string body;
  bool failed = false;
};

size_t import_body(char* bytes, size_t size, size_t count, void* pointer) noexcept {
  auto& transfer = *static_cast<ImportTransfer*>(pointer);
  try {
    require_import(size == 0 || count <= std::numeric_limits<std::size_t>::max() / size);
    const auto length = size * count;
    require_import(length <= import_response_limit - transfer.body.size());
    transfer.context.consume_body(length);
    transfer.body.append(bytes, length);
    return length;
  } catch (...) {
    transfer.failed = true;
    return 0;
  }
}

size_t import_header(char* bytes, size_t size, size_t count, void* pointer) noexcept {
  auto& transfer = *static_cast<ImportTransfer*>(pointer);
  try {
    transfer.context.checkpoint();
    require_import(size == 0 || count <= std::numeric_limits<std::size_t>::max() / size);
    std::string line(bytes, size * count);
    std::transform(line.begin(), line.end(), line.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    if (line.starts_with("content-encoding:")) {
      const auto value = line.substr(17);
      const auto first = value.find_first_not_of(" \t\r\n");
      const auto last = value.find_last_not_of(" \t\r\n");
      require_import(first != std::string::npos &&
                     value.substr(first, last - first + 1) == "identity");
    }
    return size * count;
  } catch (...) {
    transfer.failed = true;
    return 0;
  }
}

int import_progress(void* pointer, curl_off_t, curl_off_t received, curl_off_t,
                    curl_off_t) noexcept {
  auto& transfer = *static_cast<ImportTransfer*>(pointer);
  try {
    transfer.context.checkpoint();
    require_import(received <= static_cast<curl_off_t>(import_response_limit));
    return 0;
  } catch (...) {
    transfer.failed = true;
    return 1;
  }
}
}  // namespace

void validate_github_state_branch(const std::string& branch) { require_branch(branch); }

ImportContext::ImportContext(std::chrono::milliseconds budget) {
  require_import(budget.count() > 0 && budget <= std::chrono::seconds(30));
  deadline_ = std::chrono::steady_clock::now() + budget;
}

void ImportContext::checkpoint() const {
  require_import(std::chrono::steady_clock::now() < deadline_);
}

long ImportContext::remaining_ms() const {
  checkpoint();
  // A positive curl timeout is mandatory: zero would disable its deadline.
  return std::max<long>(1, std::chrono::duration_cast<std::chrono::milliseconds>(
                               deadline_ - std::chrono::steady_clock::now())
                               .count());
}

void ImportContext::consume_body(std::size_t bytes) {
  checkpoint();
  require_import(bytes <= import_total_limit - received_);
  received_ += bytes;
}

CurlGitHubClient::CurlGitHubClient(std::string repo, std::string token, int loopback_port)
    : CurlGitHubClient(std::move(repo), std::move(token)) {
  require_import(loopback_port > 0 && loopback_port <= 65535);
  import_loopback_port_ = loopback_port;
}

bool CurlGitHubClient::import_resolver_supports_timeout() const {
  const auto* version = curl_version_info(CURLVERSION_NOW);
  return version && (version->features & CURL_VERSION_ASYNCHDNS) != 0;
}

CurlGitHubClient::Response CurlGitHubClient::import_request_(const char* method,
                                                             const std::string& path,
                                                             const std::string& payload,
                                                             ImportContext& context) const {
  context.checkpoint();
  // NOSIGNAL cannot bound a synchronous resolver's DNS lookup.
  require_import(import_resolver_supports_timeout());
  require_repository(repo_);
  require_import(!token_.empty() && token_.size() <= 4096 &&
                 std::none_of(token_.begin(), token_.end(),
                              [](unsigned char c) { return c < 33 || c == 127; }));
  require_import(payload.size() <= import_response_limit);
  std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
  require_import(curl != nullptr);
  std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(nullptr, curl_slist_free_all);
  for (const auto& value :
       {std::string("Accept: application/vnd.github+json"),
        std::string("X-GitHub-Api-Version: 2022-11-28"),
        std::string("Content-Type: application/json"), std::string("User-Agent: Agamemnon/1.0"),
        "Authorization: Bearer " + token_}) {
    auto* next = curl_slist_append(headers.get(), value.c_str());
    require_import(next != nullptr);
    headers.release();
    headers.reset(next);
  }
  const std::string origin = import_loopback_port_ == 0
                                 ? "https://api.github.com"
                                 : "http://127.0.0.1:" + std::to_string(import_loopback_port_);
  const auto url = origin + path;
  ImportTransfer transfer{context, {}, false};
  const auto set = [&](auto option, auto value) {
    require_import(curl_easy_setopt(curl.get(), option, value) == CURLE_OK);
  };
  set(CURLOPT_URL, url.c_str());
  set(CURLOPT_HTTPHEADER, headers.get());
  set(CURLOPT_CUSTOMREQUEST, method);
  set(CURLOPT_NOSIGNAL, 1L);
  set(CURLOPT_TIMEOUT_MS, context.remaining_ms());
  set(CURLOPT_CONNECTTIMEOUT_MS, std::min(1000L, context.remaining_ms()));
  set(CURLOPT_FOLLOWLOCATION, 0L);
  set(CURLOPT_MAXREDIRS, 0L);
  set(CURLOPT_PROXY, "");
  set(CURLOPT_NOPROXY, "*");
  set(CURLOPT_NETRC, static_cast<long>(CURL_NETRC_IGNORED));
  set(CURLOPT_SSL_VERIFYPEER, 1L);
  set(CURLOPT_SSL_VERIFYHOST, 2L);
  set(CURLOPT_ACCEPT_ENCODING, "identity");
  set(CURLOPT_HTTP_CONTENT_DECODING, 0L);
  set(CURLOPT_WRITEFUNCTION, &import_body);
  set(CURLOPT_WRITEDATA, &transfer);
  set(CURLOPT_HEADERFUNCTION, &import_header);
  set(CURLOPT_HEADERDATA, &transfer);
  set(CURLOPT_XFERINFOFUNCTION, &import_progress);
  set(CURLOPT_XFERINFODATA, &transfer);
  set(CURLOPT_NOPROGRESS, 0L);
  if (std::string_view(method) != "GET") {
    set(CURLOPT_POSTFIELDS, payload.data());
    set(CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(payload.size()));
  }
  const auto code = curl_easy_perform(curl.get());
  context.checkpoint();
  require_import(code == CURLE_OK && !transfer.failed);
  long status = 0;
  require_import(curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status) == CURLE_OK);
  return {status, std::move(transfer.body), {}};
}

json CurlGitHubClient::import_graphql_(const char* query, const json& variables,
                                       ImportContext& context) const {
  const auto response = import_request_(
      "POST", "/graphql", json{{"query", query}, {"variables", variables}}.dump(), context);
  require_import(response.status == 200);
  const auto document = import_json(response.body, context);
  require_import(document.is_object() && document.value("data", json()).is_object() &&
                 (!document.contains("errors") || document["errors"].empty()));
  return document["data"];
}

json CurlGitHubClient::import_work_issue(const std::string& owner, const std::string& name,
                                         int number, ImportContext& context) {
  require_import(repository_part(owner) && repository_part(name) && number > 0);
  return import_graphql_(
      "query($owner:String!,$name:String!,$number:Int!){repository(owner:$owner,name:$name){id "
      "nameWithOwner issue(number:$number){__typename id number url state title body updatedAt}}}",
      {{"owner", owner}, {"name", name}, {"number", number}}, context);
}

json CurlGitHubClient::import_plan_comment(const std::string& id, ImportContext& context) {
  require_import(!id.empty() && id.size() <= 128);
  return import_graphql_(
      "query($id:ID!){node(id:$id){__typename ... on IssueComment{id body updatedAt issue{id}}}}",
      {{"id", id}}, context);
}

std::optional<ImportFence> CurlGitHubClient::import_read_fence(const std::string& branch,
                                                               const std::string& key,
                                                               ImportContext& context) {
  require_fence(branch, key);
  return read_fence_(branch, "fleet/imports/" + key + ".json", context);
}

std::optional<ImportFence> CurlGitHubClient::build_read_fence(const std::string& branch,
                                                              ImportContext& context) {
  require_branch(branch);
  return read_fence_(branch, "fleet/build-admission/current.json", context);
}

std::optional<ImportFence> CurlGitHubClient::read_fence_(const std::string& branch,
                                                         const std::string& path,
                                                         ImportContext& context) {
  const auto response = import_request_(
      "GET", "/repos/" + repo_ + "/contents/" + path + "?ref=" + url_segment(branch), {}, context);
  if (response.status == 404) {
    const auto check =
        import_request_("GET", "/repos/" + repo_ + "/branches/" + url_segment(branch), {}, context);
    require_import(check.status == 200);
    const auto document = import_json(check.body, context);
    require_import(document.is_object() && document.value("name", json()) == branch &&
                   document.value("commit", json()).is_object() &&
                   document["commit"].value("sha", json()).is_string() &&
                   lower_hex(document["commit"]["sha"].get<std::string>(), 40));
    return std::nullopt;
  }
  require_import(response.status == 200);
  const auto data = import_json(response.body, context);
  require_import(data.is_object() && data.value("type", json()) == "file" &&
                 data.value("path", json()) == path && data.value("encoding", json()) == "base64" &&
                 data.value("sha", json()).is_string() &&
                 lower_hex(data["sha"].get<std::string>(), 40) &&
                 data.value("content", json()).is_string());
  const auto document = import_json(base64_decode(data["content"].get<std::string>()), context);
  require_import(document.is_object());
  return ImportFence{data["sha"].get<std::string>(), document};
}

ImportFence CurlGitHubClient::import_write_fence(const std::string& branch, const std::string& key,
                                                 const json& document,
                                                 const std::optional<std::string>& expected_sha,
                                                 ImportContext& context) {
  require_fence(branch, key);
  return write_fence_(branch, "fleet/imports/" + key + ".json", "Record Fleet import attempt",
                      document, expected_sha, context);
}

ImportFence CurlGitHubClient::build_write_fence(const std::string& branch, const json& document,
                                                const std::optional<std::string>& expected_sha,
                                                ImportContext& context) {
  require_branch(branch);
  return write_fence_(branch, "fleet/build-admission/current.json", "Record Fleet build attempt",
                      document, expected_sha, context);
}

ImportFence CurlGitHubClient::write_fence_(const std::string& branch, const std::string& path,
                                           const std::string& message, const json& document,
                                           const std::optional<std::string>& expected_sha,
                                           ImportContext& context) {
  require_import(document.is_object() && (!expected_sha || lower_hex(*expected_sha, 40)));
  const auto text = document.dump() + "\n";
  require_import(text.size() <= fence_limit);
  json payload{{"message", message}, {"branch", branch}, {"content", base64_encode(text)}};
  if (expected_sha) payload["sha"] = *expected_sha;
  const auto response =
      import_request_("PUT", "/repos/" + repo_ + "/contents/" + path, payload.dump(), context);
  require_import(response.status == 200 || response.status == 201);
  const auto ack = import_json(response.body, context);
  require_import(ack.is_object() && ack.value("content", json()).is_object() &&
                 ack["content"].value("path", json()) == path &&
                 ack["content"].value("sha", json()).is_string() &&
                 lower_hex(ack["content"]["sha"].get<std::string>(), 40) &&
                 ack.value("commit", json()).is_object() &&
                 ack["commit"].value("sha", json()).is_string() &&
                 lower_hex(ack["commit"]["sha"].get<std::string>(), 40));
  const auto observed = read_fence_(branch, path, context);
  require_import(observed && observed->sha == ack["content"]["sha"].get<std::string>() &&
                 observed->document.dump() + "\n" == text);
  return *observed;
}
}  // namespace agamemnon
