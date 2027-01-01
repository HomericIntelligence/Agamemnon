#pragma once

#include "agamemnon/factory_pipeline.hpp"

#include <algorithm>
#include <chrono>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "nlohmann/json.hpp"

namespace agamemnon {

using json = nlohmann::json;

/// Validate an existing state branch name without external access.
void validate_github_state_branch(const std::string& branch);

/// One import's shared monotonic deadline and received-body budget.
class ImportContext {
 public:
  explicit ImportContext(std::chrono::milliseconds budget = std::chrono::seconds(30));
  void checkpoint() const;
  long remaining_ms() const;
  void consume_body(std::size_t bytes);

 private:
  std::chrono::steady_clock::time_point deadline_;
  std::size_t received_{0};
};

struct ImportFence {
  std::string sha;
  json document;
};

/// Abstract interface for GitHub Issues API operations used by Store.
class IGitHubClient {
 public:
  virtual ~IGitHubClient() = default;

  // Import methods deliberately do not fall back to unbounded generic operations.
  virtual json import_work_issue(const std::string&, const std::string&, int, ImportContext&) {
    throw std::runtime_error("bounded GitHub import is unsupported");
  }
  virtual json import_plan_comment(const std::string&, ImportContext&) {
    throw std::runtime_error("bounded GitHub import is unsupported");
  }
  virtual std::optional<ImportFence> import_read_fence(const std::string&, const std::string&,
                                                       ImportContext&) {
    throw std::runtime_error("bounded GitHub import is unsupported");
  }
  virtual ImportFence import_write_fence(const std::string&, const std::string&, const json&,
                                         const std::optional<std::string>&, ImportContext&) {
    throw std::runtime_error("bounded GitHub import is unsupported");
  }
  virtual std::optional<ImportFence> build_read_fence(const std::string&, ImportContext&) {
    throw std::runtime_error("durable build admission is unsupported");
  }
  virtual ImportFence build_write_fence(const std::string&, const json&,
                                        const std::optional<std::string>&, ImportContext&) {
    throw std::runtime_error("durable build admission is unsupported");
  }

  /// Returns all open issue bodies with the given label.
  virtual std::vector<json> list_issues(std::string_view label) = 0;

  /// Fleet ownership cannot disappear when a backing issue is closed.
  /// Clients without complete enumeration must fail closed.
  virtual std::vector<json> list_issues_including_closed(std::string_view) {
    throw std::runtime_error("complete GitHub issue enumeration is unsupported");
  }

  /// Creates a new issue; returns the issue number as a string.
  virtual std::string create_issue(std::string_view title, std::string_view body,
                                   std::string_view label) = 0;

  /// Replaces the body of an existing issue (identified by number string).
  virtual void update_issue_body(std::string_view issue_number, std::string_view body) = 0;

  /// Closes an issue (soft-delete).
  virtual void close_issue(std::string_view issue_number) = 0;

  /// Projects the authoritative factory labels onto a repository issue.
  /// Implementations remove every existing state:* label, add state_label,
  /// add or remove attention:clarification, preserve unrelated labels in one
  /// replace operation, and verify the result by readback.
  virtual std::vector<std::string> apply_issue_labels(const std::string& repository, int issue,
                                                      const std::string& state_label,
                                                      bool clarification) {
    (void)repository;
    (void)issue;
    (void)state_label;
    (void)clarification;
    throw std::runtime_error("issue label projection is unsupported");
  }
  /// Returns GraphQL data; transport and GraphQL errors must throw.
  virtual json graphql(const std::string&, const json&) {
    throw std::runtime_error("GitHub GraphQL is unsupported");
  }
  /// Reads current issue state, assignees, and labels from GitHub. Transport or
  /// malformed-response errors must throw so callers fail closed.
  virtual FactoryIssueReadback factory_issue_readback(const std::string& repository, int issue) {
    (void)repository;
    (void)issue;
    throw std::runtime_error("GitHub issue readback is unsupported");
  }
  /// Enumerates open issues for one repository so polling can recover lost or
  /// out-of-order intake webhooks. Pull requests are excluded.
  virtual std::vector<FactoryIntakeIssue> list_factory_issues(const std::string& repository) {
    (void)repository;
    throw std::runtime_error("factory issue enumeration is unsupported");
  }
  /// Reads the current head SHA of one pull request so reconciliation can
  /// invalidate approvals when a push or rebase changes the head outside the
  /// worker artifact path.
  virtual FactoryPullRequestHead factory_pull_request_head(const std::string& repository,
                                                           int pull_request) {
    (void)repository;
    (void)pull_request;
    throw std::runtime_error("factory pull request readback is unsupported");
  }
  /// Ensures exactly one issue comment containing marker exists and returns
  /// its id. Implementations search existing comments before creating.
  virtual std::string ensure_factory_issue_comment(const std::string& repository, int issue,
                                                   const std::string& marker,
                                                   const std::string& body) {
    (void)repository;
    (void)issue;
    (void)marker;
    (void)body;
    throw std::runtime_error("factory issue comment publication is unsupported");
  }
  /// Ensures exactly one child issue containing marker exists and returns its
  /// issue number. Implementations search existing child issues before
  /// creating a new issue assigned to the factory identity.
  virtual int ensure_factory_child_issue(const std::string& repository, const std::string& marker,
                                         const std::string& title, const std::string& body,
                                         const std::string& state_label,
                                         const std::string& assignee) {
    (void)repository;
    (void)marker;
    (void)title;
    (void)body;
    (void)state_label;
    (void)assignee;
    throw std::runtime_error("factory child issue publication is unsupported");
  }
  /// Reads current-head merge gates from GitHub. Transport, GraphQL, rules,
  /// protection, or event uncertainty must throw so callers fail closed.
  virtual MergeGateReadback factory_merge_gate_readback(const std::string& repository,
                                                        int pull_request,
                                                        const std::string& head_sha) {
    (void)repository;
    (void)pull_request;
    (void)head_sha;
    throw std::runtime_error("factory merge gate readback is unsupported");
  }
};

/// In-memory stub for unit tests — zero network, zero GitHub tokens needed.
class MockGitHubClient : public IGitHubClient {
 public:
  struct Call {
    std::string method;
    std::string arg1;
    std::string arg2;
    std::string arg3;
  };

  std::vector<json> list_issues(std::string_view label) override {
    calls.push_back({"list_issues", std::string(label), {}, {}});
    if (!fail_list_on_label.empty() && fail_list_on_label == std::string(label)) {
      throw std::runtime_error("simulated GitHub list failure for label: " + std::string(label));
    }
    auto it = seed_issues.find(std::string(label));
    if (it == seed_issues.end()) return {};
    return it->second;
  }

  std::vector<json> list_issues_including_closed(std::string_view label) override {
    return list_issues(label);
  }

  std::optional<ImportFence> import_read_fence(const std::string& branch, const std::string& key,
                                               ImportContext& context) override {
    context.checkpoint();
    const auto found = import_fences.find(branch + "/" + key);
    if (found == import_fences.end()) return std::nullopt;
    return found->second;
  }

  ImportFence import_write_fence(const std::string& branch, const std::string& key,
                                 const json& document, const std::optional<std::string>& expected,
                                 ImportContext& context) override {
    context.checkpoint();
    const auto identity = branch + "/" + key;
    const auto found = import_fences.find(identity);
    if ((!expected && found != import_fences.end()) ||
        (expected && (found == import_fences.end() || *expected != found->second.sha)))
      throw std::runtime_error("mock conditional fence conflict");
    const auto revision = std::to_string(++import_fence_revision_);
    ImportFence confirmed{std::string(40 - revision.size(), '0') + revision, document};
    import_fences[identity] = confirmed;
    return confirmed;
  }

  std::optional<ImportFence> build_read_fence(const std::string& branch,
                                              ImportContext& context) override {
    context.checkpoint();
    if (branch.empty()) throw std::runtime_error("mock build branch is required");
    return mock_build_fence;
  }

  ImportFence build_write_fence(const std::string& branch, const json& document,
                                const std::optional<std::string>& expected,
                                ImportContext& context) override {
    context.checkpoint();
    if (branch.empty() || (mock_build_fence ? expected != std::optional(mock_build_fence->sha)
                                            : expected.has_value()))
      throw std::runtime_error("mock conditional build fence conflict");
    const auto revision = std::to_string(++import_fence_revision_);
    mock_build_fence = ImportFence{std::string(40 - revision.size(), '0') + revision, document};
    return *mock_build_fence;
  }

  std::string create_issue(std::string_view title, std::string_view body,
                           std::string_view label) override {
    calls.push_back({"create_issue", std::string(title), std::string(body), std::string(label)});
    std::string num = std::to_string(++next_issue_number_);
    created_issues[num] = {
        {"title", std::string(title)}, {"body", std::string(body)}, {"label", std::string(label)}};
    return num;
  }

  void update_issue_body(std::string_view issue_number, std::string_view body) override {
    calls.push_back({"update_issue_body", std::string(issue_number), std::string(body), {}});
    auto it = created_issues.find(std::string(issue_number));
    if (it != created_issues.end()) it->second["body"] = std::string(body);
    updated_bodies[std::string(issue_number)] = std::string(body);
  }

  void close_issue(std::string_view issue_number) override {
    calls.push_back({"close_issue", std::string(issue_number), {}, {}});
    closed_issues.push_back(std::string(issue_number));
  }

  std::vector<std::string> apply_issue_labels(const std::string& repository, int issue,
                                              const std::string& state_label,
                                              bool clarification) override {
    const auto key = repository + "#" + std::to_string(issue);
    calls.push_back({"apply_issue_labels", repository, std::to_string(issue), state_label});
    if (fail_label_projection)
      throw std::runtime_error("simulated GitHub label projection failure");
    std::vector<std::string> final_labels;
    for (const auto& current : issue_labels[key]) {
      if (current.starts_with("state:") || current == "attention:clarification") continue;
      if (std::find(final_labels.begin(), final_labels.end(), current) == final_labels.end())
        final_labels.push_back(current);
    }
    final_labels.push_back(state_label);
    if (clarification) final_labels.push_back("attention:clarification");
    issue_labels[key] = final_labels;
    if (label_readback_override) return *label_readback_override;
    return final_labels;
  }

  MergeGateReadback factory_merge_gate_readback(const std::string& repository, int pull_request,
                                                const std::string& head_sha) override {
    calls.push_back(
        {"factory_merge_gate_readback", repository, std::to_string(pull_request), head_sha});
    if (fail_merge_gate_readback) throw std::runtime_error("simulated GitHub merge gate failure");
    if (!merge_gate_readback)
      throw std::runtime_error("simulated missing GitHub merge gate readback");
    return *merge_gate_readback;
  }

  FactoryIssueReadback factory_issue_readback(const std::string& repository, int issue) override {
    calls.push_back({"factory_issue_readback", repository, std::to_string(issue), {}});
    if (fail_factory_issue_readback)
      throw std::runtime_error("simulated GitHub issue readback failure");
    const auto key = repository + "#" + std::to_string(issue);
    const auto found = factory_issue_readbacks.find(key);
    if (found == factory_issue_readbacks.end())
      throw std::runtime_error("simulated missing GitHub issue readback");
    return found->second;
  }

  std::vector<FactoryIntakeIssue> list_factory_issues(const std::string& repository) override {
    calls.push_back({"list_factory_issues", repository, {}, {}});
    if (fail_factory_issue_list)
      throw std::runtime_error("simulated GitHub issue enumeration failure");
    const auto found = factory_intake_issues.find(repository);
    if (found == factory_intake_issues.end()) return {};
    return found->second;
  }

  FactoryPullRequestHead factory_pull_request_head(const std::string& repository,
                                                   int pull_request) override {
    calls.push_back({"factory_pull_request_head", repository, std::to_string(pull_request), {}});
    if (fail_factory_pull_request_read)
      throw std::runtime_error("simulated GitHub pull request readback failure");
    const auto key = repository + "#" + std::to_string(pull_request);
    const auto found = factory_pull_request_heads.find(key);
    if (found == factory_pull_request_heads.end())
      throw std::runtime_error("simulated missing GitHub pull request readback");
    return found->second;
  }

  std::string ensure_factory_issue_comment(const std::string& repository, int issue,
                                           const std::string& marker,
                                           const std::string& body) override {
    calls.push_back({"ensure_factory_issue_comment", repository, std::to_string(issue), marker});
    if (fail_factory_issue_comment)
      throw std::runtime_error("simulated GitHub issue comment failure");
    auto& comments = issue_comments[repository + "#" + std::to_string(issue)];
    for (const auto& [id, existing] : comments)
      if (existing.find(marker) != std::string::npos) return id;
    const std::string id = "comment-" + std::to_string(++next_comment_number_);
    comments.emplace_back(id, body);
    return id;
  }

  int ensure_factory_child_issue(const std::string& repository, const std::string& marker,
                                 const std::string& title, const std::string& body,
                                 const std::string& state_label,
                                 const std::string& assignee) override {
    calls.push_back({"ensure_factory_child_issue", repository, marker, title});
    ++factory_child_issue_calls;
    if (fail_factory_child_issue || (fail_factory_child_issue_at_call > 0 &&
                                     factory_child_issue_calls == fail_factory_child_issue_at_call))
      throw std::runtime_error("simulated GitHub child issue failure");
    for (const auto& [existing_marker, issue] : created_child_issues) {
      if (existing_marker == marker) return issue.at("number").get<int>();
    }
    const int number = ++next_issue_number_;
    created_child_issues[marker] = {{"number", number},     {"repository", repository},
                                    {"title", title},       {"body", body},
                                    {"label", state_label}, {"assignee", assignee}};
    return number;
  }

  /// Seeded labels keyed by "owner/name#issue".
  std::unordered_map<std::string, std::vector<std::string>> issue_labels;
  /// When set, apply_issue_labels reports these labels instead of what it wrote
  /// (simulates a failed readback verification).
  std::optional<std::vector<std::string>> label_readback_override;
  bool fail_label_projection = false;
  std::optional<MergeGateReadback> merge_gate_readback;
  bool fail_merge_gate_readback = false;
  std::unordered_map<std::string, FactoryIssueReadback> factory_issue_readbacks;
  bool fail_factory_issue_readback = false;
  std::unordered_map<std::string, std::vector<FactoryIntakeIssue>> factory_intake_issues;
  bool fail_factory_issue_list = false;
  std::unordered_map<std::string, FactoryPullRequestHead> factory_pull_request_heads;
  bool fail_factory_pull_request_read = false;
  std::unordered_map<std::string, std::vector<std::pair<std::string, std::string>>> issue_comments;
  bool fail_factory_issue_comment = false;
  std::unordered_map<std::string, json> created_child_issues;
  bool fail_factory_child_issue = false;
  int fail_factory_child_issue_at_call = 0;
  int factory_child_issue_calls = 0;

  /// Seed data: map label -> list of full issue JSON objects (with "body" field).
  std::unordered_map<std::string, std::vector<json>> seed_issues;

  /// When non-empty, list_issues() throws std::runtime_error for this label (simulates GitHub 404).
  std::string fail_list_on_label;

  std::vector<Call> calls;
  std::unordered_map<std::string, json> created_issues;
  std::unordered_map<std::string, std::string> updated_bodies;
  std::vector<std::string> closed_issues;
  std::unordered_map<std::string, ImportFence> import_fences;
  std::optional<ImportFence> mock_build_fence;

 private:
  int next_issue_number_{0};
  int next_comment_number_{0};
  int import_fence_revision_{0};
};

/// Real GitHub client using libcurl to call the GitHub REST API v3.
/// Requires GITHUB_TOKEN env var and a repo in "owner/repo" format.
///
/// Retry contract: do_get / do_patch automatically retry up to
/// kMaxRetries times with exponential backoff (1 s -> 2 s -> 4 s) on:
///   - transport errors (CURLcode != CURLE_OK)
///   - HTTP 5xx responses
///   - HTTP 429 responses (honors the Retry-After header when present)
///
/// 4xx responses other than 429 are NOT retried; they indicate client bugs.
/// Callers may observe up to ~7 seconds of total elapsed time per call in the
/// worst case (3 retries x (1 + 2 + 4) s backoff ceiling).
/// POST never retries at the transport layer: an uncertain create/mutation
/// must first reconcile its durable identity at the owning caller.
class CurlGitHubClient : public IGitHubClient {
 public:
  CurlGitHubClient(std::string repo, std::string token);
  ~CurlGitHubClient() override;

  std::vector<json> list_issues(std::string_view label) override;
  std::vector<json> list_issues_including_closed(std::string_view label) override;
  std::string create_issue(std::string_view title, std::string_view body,
                           std::string_view label) override;
  void update_issue_body(std::string_view issue_number, std::string_view body) override;
  void close_issue(std::string_view issue_number) override;
  std::vector<std::string> apply_issue_labels(const std::string& repository, int issue,
                                              const std::string& state_label,
                                              bool clarification) override;
  MergeGateReadback factory_merge_gate_readback(const std::string& repository, int pull_request,
                                                const std::string& head_sha) override;
  FactoryIssueReadback factory_issue_readback(const std::string& repository, int issue) override;
  std::vector<FactoryIntakeIssue> list_factory_issues(const std::string& repository) override;
  FactoryPullRequestHead factory_pull_request_head(const std::string& repository,
                                                   int pull_request) override;
  std::string ensure_factory_issue_comment(const std::string& repository, int issue,
                                           const std::string& marker,
                                           const std::string& body) override;
  int ensure_factory_child_issue(const std::string& repository, const std::string& marker,
                                 const std::string& title, const std::string& body,
                                 const std::string& state_label,
                                 const std::string& assignee) override;
  json graphql(const std::string& query, const json& variables) override;
  json import_work_issue(const std::string& owner, const std::string& name, int number,
                         ImportContext& context) override;
  json import_plan_comment(const std::string& id, ImportContext& context) override;
  std::optional<ImportFence> import_read_fence(const std::string& branch, const std::string& key,
                                               ImportContext& context) override;
  ImportFence import_write_fence(const std::string& branch, const std::string& key,
                                 const json& document,
                                 const std::optional<std::string>& expected_sha,
                                 ImportContext& context) override;
  std::optional<ImportFence> build_read_fence(const std::string& branch,
                                              ImportContext& context) override;
  ImportFence build_write_fence(const std::string& branch, const json& document,
                                const std::optional<std::string>& expected_sha,
                                ImportContext& context) override;

  // Retry / backoff constants (exposed for testing).
  static constexpr int kMaxRetries = 3;
  static constexpr int kBaseRetryMs = 1000;  // 1 s -> 2 s -> 4 s

  /// Parsed result of a single HTTP attempt (also used as the retry unit).
  struct Response {
    long status{0};
    std::string body;
    std::string retry_after;  // raw value of Retry-After response header, if any
  };

  /// Execute op with retry / exponential-backoff on transient failures.
  /// sleep_fn is called instead of std::this_thread::sleep_for (injectable for tests).
  /// label is used only for log messages (e.g. "GET", "POST").
  static Response with_retry(const std::string& label, const std::string& url,
                             std::function<Response()> op,
                             std::function<void(int /*ms*/)> sleep_fn = {});

 private:
  std::string repo_;
  std::string token_;
  int import_loopback_port_{0};
  std::vector<json> list_issues_(std::string_view label, std::string_view state);
  Response import_request_(const char* method, const std::string& path, const std::string& payload,
                           ImportContext& context) const;
  json import_graphql_(const char* query, const json& variables, ImportContext& context) const;
  std::optional<ImportFence> read_fence_(const std::string& branch, const std::string& path,
                                         ImportContext& context);
  ImportFence write_fence_(const std::string& branch, const std::string& path,
                           const std::string& message, const json& document,
                           const std::optional<std::string>& expected_sha, ImportContext& context);

 protected:
  // Only derived transport tests can select a literal loopback server.
  CurlGitHubClient(std::string repo, std::string token, int loopback_port);
  virtual bool import_resolver_supports_timeout() const;
  // Transport seam lets persistence contracts exercise real response handling
  // without network access or credentials.
  virtual Response do_get(const std::string& url) const;
  virtual Response do_post(const std::string& url, const std::string& payload) const;
  virtual Response do_post_once(const std::string& url, const std::string& payload) const;
  virtual Response do_patch(const std::string& url, const std::string& payload) const;
  virtual Response do_put(const std::string& url, const std::string& payload) const;
};

}  // namespace agamemnon
