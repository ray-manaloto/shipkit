#include "shipkit/pr_merged.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <glaze/glaze.hpp>
#include <ostream>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "shipkit/config.hpp"
#include "shipkit/git.hpp"
#include "shipkit/github.hpp"
#include "shipkit/util.hpp"

namespace shipkit {
namespace detail {

struct MergeStateJson {
  struct Commit {
    std::string oid;
  };
  struct Entry {
    std::string state;
  };
  struct Event {
    std::string typename_;
    std::optional<std::string> reason;
    std::optional<Commit> beforeCommit;
    struct glaze {
      static constexpr auto value =
        glz::object("__typename", &Event::typename_, &Event::reason, &Event::beforeCommit);
    };
  };
  struct Events {
    std::optional<std::vector<Event>> nodes;
  };
  struct PullRequest {
    std::string url;
    std::string state;
    std::string headRefOid;
    std::string baseRefName;
    std::optional<Commit> mergeCommit;
    std::optional<glz::raw_json> autoMergeRequest;
    std::optional<Entry> mergeQueueEntry;
    Events timelineItems;
  };
  struct Repository {
    std::optional<PullRequest> pullRequest;
  };
  struct Data {
    std::optional<Repository> repository;
  };
  std::optional<Data> data;
};

} // namespace detail

namespace {

using std::chrono::seconds;

constexpr std::string_view kMergeStateQuery =
  "query=query($owner:String!,$name:String!,$number:Int!){repository(owner:$owner,name:$name){"
  "pullRequest(number:$number){url state headRefOid baseRefName mergeCommit{oid} "
  "autoMergeRequest{enabledAt} mergeQueueEntry{state} timelineItems(last:1,"
  "itemTypes:[ADDED_TO_MERGE_QUEUE_EVENT,REMOVED_FROM_MERGE_QUEUE_EVENT,PULL_REQUEST_COMMIT,"
  "HEAD_REF_FORCE_PUSHED_EVENT,AUTO_MERGE_ENABLED_EVENT,AUTO_SQUASH_ENABLED_EVENT,"
  "AUTO_REBASE_ENABLED_EVENT]){nodes{__typename ... on RemovedFromMergeQueueEvent{reason "
  "beforeCommit{oid}}}}}}}";

// Leaving the queue sends no event, so a queued pull request is read again at least this often.
constexpr seconds kMaxSlice{120};
// How long GitHub may take to show a pull request in the queue, or as merged after leaving it.
constexpr seconds kSettle{120};
constexpr seconds kFailedReadPause{30};

struct Reading {
  PrMergedReport report;
  std::string url;
  bool settling = false; // GitHub may only be late.
};

// Adds why the pull request left the queue, and the failed run on its queue commit.
void explain_removal(GitHubClient const &gh, detail::MergeStateJson::Event const &event,
                     PrMergedReport &report) {
  if (!event.beforeCommit || event.beforeCommit->oid.empty()) {
    report.reason += "; GitHub names no queue commit";
    return;
  }
  // A rerun must not hide the failure that GitHub removed the pull request for.
  auto const checks =
    gh.fetch_check_runs(report.repo, event.beforeCommit->oid, event.reason == "failed_checks");
  if (!checks) {
    report.reason += "; the runs of the queue commit could not be read";
    return;
  }
  // The newest check is first, so the reverse order finds the job that failed first.
  for (auto const &check : std::views::reverse(*checks)) {
    if (check.github_actions
        && (check.conclusion == "failure" || check.conclusion == "timed_out"
            || check.conclusion == "startup_failure")) {
      report.run = check.url.substr(0, check.url.find("/job/"));
      report.reason += "; failed job: " + check.name;
      return;
    }
  }
  report.reason += "; no failed run on the queue commit";
}

auto read_once(GitHubClient const &gh, PrMergedReport const &blank, std::string const &base)
  -> Reading {
  Reading now{blank, {}, false};
  auto say = [&](ExitCode code, std::string_view result, std::string reason,
                 bool settling = false) {
    now.report.exit = static_cast<int>(code);
    now.report.result = result;
    now.report.reason = std::move(reason);
    now.settling = settling;
    return now;
  };
  auto unknown = [&](std::string reason) {
    return say(ExitCode::unknown, "unknown", std::move(reason));
  };
  auto const slash = blank.repo.find('/');
  auto const out = gh.gh_once({"api", "graphql", "-f", std::string(kMergeStateQuery), "-f",
                               "owner=" + blank.repo.substr(0, slash), "-f",
                               "name=" + blank.repo.substr(slash + 1), "-F",
                               "number=" + std::to_string(blank.pr)});
  if (!out) {
    return unknown(out.error().message);
  }
  detail::MergeStateJson answer;
  constexpr glz::opts kOpts{.error_on_unknown_keys = false};
  if (glz::read<kOpts>(answer, *out) || !answer.data || !answer.data->repository
      || !answer.data->repository->pullRequest) {
    return unknown("GitHub's answer could not be read");
  }
  auto const &pr = *answer.data->repository->pullRequest;
  if (pr.url.empty() || pr.headRefOid.empty() || pr.baseRefName.empty()
      || !pr.timelineItems.nodes) {
    return unknown("GitHub's answer is incomplete");
  }
  now.url = pr.url;
  std::string other;
  if (pr.headRefOid != blank.sha) {
    other = "the head is " + pr.headRefOid;
  } else if (pr.baseRefName != base) {
    other = "the base is " + pr.baseRefName + ", not " + base;
  }

  if (pr.state == "MERGED") {
    if (!other.empty()) {
      return say(ExitCode::check_failed, "refused", "merged, but " + other);
    }
    if (!pr.mergeCommit || pr.mergeCommit->oid.empty()) {
      return unknown("GitHub says merged, but names no merge commit");
    }
    now.report.merge_commit = pr.mergeCommit->oid;
    return say(ExitCode::ok, "merged", "");
  }
  if (pr.state == "CLOSED") {
    return say(ExitCode::check_failed, "refused", "closed without a merge");
  }
  if (pr.state != "OPEN") {
    return unknown("GitHub gives an unknown state: " + util::truncate_for_error(pr.state));
  }
  if (!other.empty()) {
    return say(ExitCode::check_failed, "refused", "not merged, and " + other);
  }
  if (pr.mergeQueueEntry) {
    constexpr std::array<std::string_view, 5> kStates{"QUEUED", "AWAITING_CHECKS", "MERGEABLE",
                                                      "UNMERGEABLE", "LOCKED"};
    auto const &state = pr.mergeQueueEntry->state;
    return std::ranges::contains(kStates, state)
             ? say(ExitCode::queued, "queued", state)
             : unknown("GitHub gives an unknown queue state: " + util::truncate_for_error(state));
  }
  // GitHub lists the events by time. A removal before a push or a new request is an old attempt.
  auto const last = pr.timelineItems.nodes->empty() ? detail::MergeStateJson::Event{"none", {}, {}}
                                                    : pr.timelineItems.nodes->back();
  if (last.typename_ == "AddedToMergeQueueEvent") {
    return say(ExitCode::queued, "queued", "entered the merge queue");
  }
  if (last.typename_ != "RemovedFromMergeQueueEvent") {
    constexpr std::array<std::string_view, 3> kPushes{"none", "PullRequestCommit",
                                                      "HeadRefForcePushedEvent"};
    if (!std::ranges::contains(kPushes, last.typename_)
        && !last.typename_.ends_with("EnabledEvent")) {
      return unknown("GitHub gives an unknown queue event");
    }
    return pr.autoMergeRequest
             ? say(ExitCode::queued, "queued", "auto-merge is on, not in the merge queue yet")
             : say(ExitCode::check_failed, "refused", "open, and not in the merge queue", true);
  }
  if (last.reason == "merged") {
    return say(ExitCode::unknown, "unknown", "left the queue as merged, but is still open", true);
  }
  (void)say(ExitCode::check_failed, "left-queue",
            util::truncate_for_error(last.reason.value_or("GitHub gives no reason")));
  explain_removal(gh, last, now.report);
  return now;
}

// Returns at an event of the pull request or after `limit`, but never at once.
void wait_for_event(ProcessRunner &runner, PrMergedOptions const &opts, std::string const &url,
                    seconds limit) {
  auto const begin = runner.now();
  ProcessSpec spec;
  // The same list as the other waits, so that gh reuses one subscription for a pull request.
  std::string const types{kPrNoCheckEventTypes};
  auto const timeout = std::to_string(limit.count()) + "s";
  spec.argv = {"gh", "event", "listen", "--resource", url, "--event", types, "--timeout", timeout};
  spec.cwd = opts.cwd;
  spec.timeout = limit + seconds{10};
  bool const event = runner.run(spec).exit_code == 0;
  runner.pause_until(begin + std::min(limit, event ? kMinRereadInterval : kFailedReadPause));
}

} // namespace

auto to_json_line(PrMergedReport const &report) -> std::string {
  struct Opts : glz::opts {
    bool escape_control_characters = true;
  };
  return glz::write<Opts{}>(report).value_or("{}");
}

auto run_pr_merged(ProcessRunner &runner, PrMergedOptions const &opts, std::ostream &log,
                   std::function<void(PrMergedReport const &)> const &confirmed) -> PrMergedReport {
  PrMergedReport blank;
  blank.pr = opts.pr_number;
  blank.sha = opts.head_sha;
  auto unknown = [&](std::string reason) {
    blank.reason = std::move(reason);
    confirmed(blank);
    return blank;
  };
  (void)unknown("no confirmed answer from GitHub yet");
  auto const wait = parse_duration_seconds(opts.wait);
  if (opts.pr_number <= 0) {
    return unknown("--pr must be a positive number");
  }
  if (opts.head_sha.size() != 40
      || opts.head_sha.find_first_not_of("0123456789abcdef") != std::string::npos) {
    return unknown("--sha must be a full commit of 40 lowercase hexadecimal digits");
  }
  if (!wait || *wait > std::chrono::days{7}) {
    return unknown("--wait must be a duration such as 30m, 7d at most");
  }
  GitHubClient const gh(runner, opts.cwd);
  auto const repo = gh.detect_repo();
  if (!repo) {
    return unknown(repo.error().message);
  }
  blank.repo = repo->name_with_owner;
  std::string base = opts.base_branch.value_or("");
  if (base.empty()) {
    auto const config = GitClient(runner, opts.cwd).toplevel().and_then(load_repo_config);
    if (!config) {
      return unknown(config.error().message);
    }
    base = config->base_branch.empty() ? repo->default_branch : config->base_branch;
  }
  confirmed(blank);

  auto settled = runner.now();
  auto const deadline = settled + *wait;
  bool was_queued = false;
  std::string previous;
  while (true) {
    auto const [report, url, settling] = read_once(gh, blank, base);
    auto const now = runner.now();
    bool const queued = report.result == "queued";
    was_queued = was_queued || queued;
    // A removal from before this wait may only mean that GitHub shows the new entry late.
    bool const late = settling || (report.result == "left-queue" && !was_queued);
    // Merged and queued count at once. Everything else has to be read twice in a row.
    auto const answer = url.empty() ? "unreadable" : report.result + report.reason;
    bool const sure = queued || report.result == "merged" || answer == previous;
    if (answer != previous) {
      settled = std::min<std::chrono::steady_clock::time_point>(deadline, now + kSettle);
      log << "pr:merged: #" << report.pr << " " << report.result
          << (report.reason.empty() ? "" : ": " + report.reason) << '\n';
    }
    if (sure && (queued ? now >= deadline : !late || now >= settled)) {
      confirmed(report);
      return report;
    }
    if (now > deadline + kSettle) {
      return unknown("GitHub's answers keep changing, the last one: " + report.result);
    }
    previous = answer;
    if (sure) {
      if (queued) { // Any other answer is not final before `settled`.
        confirmed(report);
      }
      auto const left = std::chrono::ceil<seconds>((queued ? deadline : settled) - now);
      wait_for_event(runner, opts, url, std::min(left, kMaxSlice));
    } else {
      bool const failed = url.empty() && now + kFailedReadPause <= deadline;
      runner.pause_until(now + (failed ? kFailedReadPause : seconds{5}));
    }
  }
}

} // namespace shipkit
