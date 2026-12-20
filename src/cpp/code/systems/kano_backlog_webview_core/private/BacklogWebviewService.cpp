#include "KanoBacklog.BacklogWebviewService.hpp"

#include "kano/backlog_core/models/models.hpp"
#include "kano/backlog_core/state/state_machine.hpp"
#include "kano/backlog_ops/index/backlog_index.hpp"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <deque>
#include <fstream>
#include <functional>
#include <iomanip>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <tuple>
#include <unordered_set>

import KanoBacklogWebview.Strings;

namespace kano::backlog::webview {

namespace {

constexpr const char* kDefaultReviewActorAlias = "human-reviewer";
constexpr size_t kGraphExpansionScanLimit = 20000;

std::string Trim(const std::string& value);

std::string GraphExpansionKindName(const GraphExpansionKind expansion) {
  switch (expansion) {
    case GraphExpansionKind::Inbound:
      return "inbound";
    case GraphExpansionKind::Outbound:
      return "outbound";
    case GraphExpansionKind::Children:
      return "children";
    case GraphExpansionKind::Related:
      return "related";
  }
  throw std::logic_error("unhandled graph expansion kind");
}

std::optional<GraphExpansionKind> ParseGraphExpansionKind(
    const std::string& rawExpansion) {
  const auto expansion = text::ToLower(Trim(rawExpansion));
  if (expansion == "inbound") {
    return GraphExpansionKind::Inbound;
  }
  if (expansion == "outbound") {
    return GraphExpansionKind::Outbound;
  }
  if (expansion == "children") {
    return GraphExpansionKind::Children;
  }
  if (expansion == "related") {
    return GraphExpansionKind::Related;
  }
  return std::nullopt;
}

struct GraphModePreset {
  std::string id;
  std::string label;
  std::string description;
  std::string reviewQuestion;
  std::string scopeNote;
  std::set<std::string> defaultEdgeKinds;
  std::vector<std::string> semanticFocus;
  bool showDependencyCycles = false;
};

const std::vector<GraphModePreset>& GraphModePresets() {
  static const std::vector<GraphModePreset> kPresets = {
      {"dependency",
       "Dependencies",
       "Review only recorded blocker relationships and their bounded upstream/downstream impact.",
       "What blocks this item, and what delivery work is blocked by it?",
       "Uses only links.blocks and links.blocked_by; structure, topics, and related refs require their explicit modes.",
       {"blocks", "blocked_by"},
       {"dependency"},
       true},
      {"structure",
       "Structure",
       "Show the explicit parent-child hierarchy without mixing in blocking or non-blocking references.",
       "How is this work item structured inside the current Product Map hierarchy?",
       "Uses only recorded parent links; no extra dependency or design-history inference is added.",
       {"parent"},
       {"structural"},
       false},
      {"cycles",
       "Dependency cycles",
       "Reduce the canvas to dependency edges so cycle diagnostics stay focused on blocker relationships.",
       "Is there a blocker loop that needs a human break-the-cycle decision?",
       "Dependency cycle semantics remain based only on dependency edges.",
       {"blocks", "blocked_by"},
       {"dependency"},
       true},
      {"related",
       "Related refs",
       "Show non-blocking reference links that connect nearby work without claiming a delivery dependency.",
       "Which neighboring items are relevant context but not true blockers?",
       "Uses recorded relates links only; it does not invent implied dependencies.",
       {"relates"},
       {"reference"},
       false},
      {"product_memory",
       "Product memory",
       "Show grouping and context edges already present in the backlog metadata.",
       "What shared topic context is already recorded for this work?",
       "Currently limited to recorded topic membership; it does not promise unsupported design-history or evolution edges.",
       {"topic-membership"},
       {"grouping"},
       false},
  };
  return kPresets;
}

const GraphModePreset& DefaultGraphModePreset() {
  return GraphModePresets().front();
}

const GraphModePreset* FindGraphModePreset(const std::string& mode) {
  for (const auto& preset : GraphModePresets()) {
    if (preset.id == mode) {
      return &preset;
    }
  }
  return nullptr;
}

Json::Value GraphModePresetJson(const GraphModePreset& preset) {
  Json::Value value(Json::objectValue);
  value["id"] = preset.id;
  value["label"] = preset.label;
  value["description"] = preset.description;
  value["review_question"] = preset.reviewQuestion;
  value["scope_note"] = preset.scopeNote;
  value["shows_dependency_cycles"] = preset.showDependencyCycles;
  value["default_edge_kinds"] = Json::arrayValue;
  for (const auto& edgeKind : preset.defaultEdgeKinds) {
    value["default_edge_kinds"].append(edgeKind);
  }
  value["semantic_focus"] = Json::arrayValue;
  for (const auto& semantic : preset.semanticFocus) {
    value["semantic_focus"].append(semantic);
  }
  return value;
}

struct ResolvedGraphMode {
  const GraphModePreset* preset = nullptr;
  std::string requested;
  bool explicitMode = false;
  bool fallbackUsed = false;
  bool unknownMode = false;
};

ResolvedGraphMode ResolveGraphMode(std::optional<std::string> mode) {
  ResolvedGraphMode resolved;
  resolved.preset = &DefaultGraphModePreset();
  resolved.explicitMode = mode.has_value();
  resolved.requested = text::ToLower(Trim(mode.value_or("")));
  if (resolved.requested.empty()) {
    return resolved;
  }
  if (const auto* preset = FindGraphModePreset(resolved.requested)) {
    resolved.preset = preset;
    return resolved;
  }
  resolved.fallbackUsed = true;
  resolved.unknownMode = true;
  return resolved;
}

std::string Trim(const std::string& value) {
  const auto first = value.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) {
    return "";
  }
  const auto last = value.find_last_not_of(" \t\r\n");
  return value.substr(first, last - first + 1);
}

std::string Unquote(const std::string& value) {
  const auto trimmed = Trim(value);
  if (trimmed.size() >= 2) {
    const char first = trimmed.front();
    const char last = trimmed.back();
    if ((first == '"' && last == '"') || (first == '\'' && last == '\'')) {
      return trimmed.substr(1, trimmed.size() - 2);
    }
  }
  return trimmed;
}

std::string NormalizeNullToken(std::string value) {
  const auto lowered = text::ToLower(Trim(value));
  if (lowered == "null" || lowered == "none" || lowered == "~") {
    return "";
  }
  return value;
}

std::vector<std::string> SplitLines(const std::string& text) {
  std::vector<std::string> lines;
  std::stringstream stream(text);
  std::string line;
  while (std::getline(stream, line)) {
    lines.push_back(line);
  }
  return lines;
}

std::string ReadTextFile(const std::filesystem::path& path, bool& ok,
                         std::string& error) {
  ok = false;
  error.clear();
  std::ifstream input(path);
  if (!input.is_open()) {
    error = "Failed to open file";
    return "";
  }
  std::stringstream buffer;
  buffer << input.rdbuf();
  ok = true;
  return buffer.str();
}

bool StartsWith(const std::string& value, const std::string& prefix) {
  return value.rfind(prefix, 0) == 0;
}

std::vector<std::string> SplitCsv(const std::string& value) {
  std::vector<std::string> result;
  std::stringstream stream(value);
  std::string token;
  while (std::getline(stream, token, ',')) {
    auto trimmed = Trim(token);
    if (!trimmed.empty()) {
      result.push_back(trimmed);
    }
  }
  return result;
}

std::string HtmlEscape(const std::string& value) {
  std::string result;
  result.reserve(value.size());
  for (const char ch : value) {
    switch (ch) {
      case '&':
        result += "&amp;";
        break;
      case '<':
        result += "&lt;";
        break;
      case '>':
        result += "&gt;";
        break;
      case '"':
        result += "&quot;";
        break;
      case '\'':
        result += "&#39;";
        break;
      default:
        result.push_back(ch);
        break;
    }
  }
  return result;
}

std::string PillClass(const std::string& value);

std::string RenderErrorPartial(const std::string& message) {
  return "<div class=\"card\" role=\"alert\"><strong>Unable to load partial</strong><div class=\"muted\">" +
         HtmlEscape(message) + "</div></div>";
}

std::string ItemMetaText(const Json::Value& item) {
  std::vector<std::string> parts;
  for (const auto& key : {"product", "type", "state", "source_kind"}) {
    if (item.isMember(key) && !item[key].asString().empty()) {
      parts.push_back(item[key].asString());
    }
  }
  parts.push_back(item.get("topic", "").asString().empty()
                      ? "Topic: none"
                      : "Topic: " + item.get("topic", "").asString());
  std::ostringstream out;
  for (size_t i = 0; i < parts.size(); ++i) {
    if (i > 0) {
      out << " / ";
    }
    out << parts[i];
  }
  return out.str();
}

std::string RenderItemLink(const Json::Value& item) {
  return "<a href=\"#\" class=\"item-link\" data-item-id=\"" +
         HtmlEscape(item.get("id", "").asString()) +
         "\" data-item-product=\"" +
         HtmlEscape(item.get("product", "").asString()) + "\">" +
         HtmlEscape(item.get("title", "").asString()) + "</a>";
}

std::string GateStateText(const std::string& state) {
  const auto lowered = text::ToLower(Trim(state));
  if (lowered == "not-run") {
    return "not run";
  }
  return lowered.empty() ? "unknown" : lowered;
}

std::string GateStateSymbol(const std::string& state) {
  const auto lowered = text::ToLower(Trim(state));
  if (lowered == "passed") {
    return "✓";
  }
  if (lowered == "failed") {
    return "!";
  }
  if (lowered == "blocked") {
    return "⛔";
  }
  return "?";
}

std::string RenderSelectableItemAttributes(const Json::Value& item) {
  return "data-selectable-item=\"true\" data-item-id=\"" +
         HtmlEscape(item.get("id", "").asString()) +
         "\" data-item-product=\"" +
         HtmlEscape(item.get("product", "").asString()) +
         "\" tabindex=\"-1\" aria-selected=\"false\" role=\"option\"";
}

std::string RenderGateBadge(const std::string& label, const Json::Value& gate) {
  const auto state = gate.get("state", "unknown").asString();
  const auto stateText = GateStateText(state);
  return "<span class=\"pill gate-badge " + PillClass(state) +
         "\" data-gate-state=\"" + HtmlEscape(state.empty() ? "unknown" : state) +
         "\" data-gate-symbol=\"" + HtmlEscape(GateStateSymbol(state)) +
         "\" title=\"" + HtmlEscape(label + " gate: " + stateText) +
         "\" aria-label=\"" + HtmlEscape(label + " gate " + stateText) +
         "\">" + HtmlEscape(label) + "</span>";
}

std::string RenderGateStrip(const Json::Value& gateStatus) {
  return "<div class=\"gate-strip\" role=\"list\" aria-label=\"Gate status\">" +
         RenderGateBadge("Ready", gateStatus["ready"]) +
         RenderGateBadge("Review", gateStatus["review"]) +
         RenderGateBadge("Done", gateStatus["done"]) + "</div>";
}

std::string RenderAssignmentValueSummary(const std::string& label,
                                         const Json::Value& value,
                                         const Json::Value& source,
                                         bool inherited,
                                         const std::string& missingValue) {
  const auto alias = value.isNull() ? "" : value.asString();
  if (alias.empty()) {
    return "<span class=\"pill missing assignment-value\" aria-label=\"" +
           HtmlEscape(label + ": " + missingValue) + "\">" +
           HtmlEscape(missingValue) + "</span>";
  }
  std::string html =
      "<span class=\"assignment-value\"><span class=\"assignment-alias\">" +
      HtmlEscape(alias) + "</span>";
  if (inherited) {
    const auto sourceText = source.isNull() ? "Source unknown" : source.asString();
    const auto inheritanceLabel =
        "Inherited from product default; source: " + sourceText;
    html += "<span class=\"pill assignment-source\" title=\"" +
            HtmlEscape(inheritanceLabel) + "\" aria-label=\"" +
            HtmlEscape(inheritanceLabel) +
            "\">Inherited from product default</span>";
  }
  html += "</span>";
  return html;
}

std::string RenderAssignmentColumnsSummary(const Json::Value& item,
                                           bool compact = false) {
  const auto& assignment = item["assignment"];
  const auto reviewerMissing =
      text::ToLower(item.get("type", "").asString()) == "bug"
          ? "Bug reviewer Missing"
          : "Not assigned";
  const auto tag = compact ? "span" : "div";
  const auto classes = compact
                           ? "assignment-columns assignment-columns-compact"
                           : "assignment-columns";
  return "<" + std::string(tag) + " class=\"" + classes +
         "\" role=\"group\" aria-label=\"Assignment\"><" + tag +
         " class=\"assignment-column\"><span class=\"detail-label\">Assignee</span>" +
         RenderAssignmentValueSummary(
             "Assignee", assignment["assignee"], assignment["owner_source"],
             assignment.get("assignee_inherited", false).asBool(), "Unassigned") +
         "</" + tag + "><" + tag +
         " class=\"assignment-column\"><span class=\"detail-label\">Reviewer</span>" +
         RenderAssignmentValueSummary(
             "Reviewer", assignment["reviewer"], assignment["reviewer_source"],
             assignment.get("reviewer_inherited", false).asBool(),
             reviewerMissing) +
         "</" + tag + "></" + tag + ">";
}

std::string RenderItemCardSummary(const Json::Value& item) {
  return "<div><code>" + HtmlEscape(item.get("id", "").asString()) +
         "</code></div><div>" + RenderItemLink(item) + "</div>" +
          RenderGateStrip(item["gate_status"]) +
          "<div class=\"muted\">" + HtmlEscape(ItemMetaText(item)) +
          "</div>" + RenderAssignmentColumnsSummary(item);
}

std::string RenderItemCardPartial(const Json::Value& item) {
  return "<div class=\"card\" " + RenderSelectableItemAttributes(item) + ">" +
         RenderItemCardSummary(item) + "</div>";
}

std::string RenderTreeNavigationSummary(const Json::Value& node);

std::string RenderTreeNodePartial(const Json::Value& node, int depth) {
  const auto nodeKey =
      node.get("product", "").asString() + "::" + node.get("id", "").asString();
  const auto label =
      "<span class=\"node-line\"><span>[" +
      HtmlEscape(node.get("type", "").asString()) + "]</span><code>" +
      HtmlEscape(node.get("id", "").asString()) + "</code>" +
      RenderItemLink(node) + "<span class=\"muted\">(" +
      HtmlEscape(ItemMetaText(node)) + ")</span>" +
      RenderTreeNavigationSummary(node) + "</span>";
  const auto& children = node["children"];
  if (children.empty()) {
    return "<li><span class=\"leaf-spacer\"></span>" + label +
           RenderAssignmentColumnsSummary(node, true) + "</li>";
  }

  std::string html = "<li><details data-node-key=\"" + HtmlEscape(nodeKey) +
                     "\" " + (depth <= 1 ? "open" : "") + "><summary>" +
                      label + RenderAssignmentColumnsSummary(node, true) +
                      "</summary><ul>";
  for (const auto& child : children) {
    html += RenderTreeNodePartial(child, depth + 1);
  }
  html += "</ul></details></li>";
  return html;
}

std::string JsonCompactString(const Json::Value& value);
std::string RenderReviewDecisionHistoryPartial(const Json::Value& history);
std::string RenderPill(const std::string& value);
std::string TruncateForReviewHistory(const std::string& value);

std::string RenderEvidenceSummaryPartial(const Json::Value& evidence) {
  const auto score = evidence.get("score", 0);
  std::ostringstream scoreText;
  if (score.isNumeric()) {
    scoreText << score.asDouble();
  } else {
    scoreText << score.asString();
  }
  std::string html = "<div class=\"muted\">Evidence score: " +
                     HtmlEscape(scoreText.str()) + "</div>";
  if (!evidence["missing"].empty()) {
    html += "<div class=\"muted\">Missing: ";
    for (const auto& missing : evidence["missing"]) {
      html += "<span class=\"pill missing\">" +
              HtmlEscape(missing.asString()) + "</span> ";
    }
    html += "</div>";
  }
  if (!evidence["validation_matrix"].empty()) {
    html += "<div class=\"muted\">Validation matrix: ";
    for (const auto& check : evidence["validation_matrix"]) {
      html += HtmlEscape(check.get("name", "").asString()) + " " +
              RenderPill(check.get("status", "unknown").asString()) + " ";
    }
    html += "</div>";
  }
  return html;
}

std::string RenderReviewDecisionHistoryPartial(const Json::Value& history) {
  std::string html = "<section class=\"panel detail-section\"><h4>Review decision history</h4>";
  if (history.get("empty", true).asBool() || history["entries"].empty()) {
    html += "<div class=\"muted\">No review decisions recorded.</div></section>";
    return html;
  }

  for (const auto& entry : history["entries"]) {
    const auto humanDecision = entry.get("human_decision", "").asString();
    const auto lane = entry.get("lane", "").asString();
    const auto reasonCode = entry.get("reason_code", "").asString();
    const auto actor = entry.get("actor_alias", "unknown").asString();
    const auto timestamp = entry.get("submitted_at", entry.get("created_at", "unknown")).asString();
    const auto rationale = entry.get("rationale", "").asString();
    const auto suggested = entry.get("suggested_decision", "").asString();
    const auto source = entry.get("source_detector", "").asString();
    const auto outcome = entry["transition"].get("outcome", "skipped").asString();
    html += "<div class=\"card\"><div><strong>" +
            HtmlEscape(humanDecision.empty() ? "Review decision" : humanDecision) +
            "</strong> " + RenderPill(outcome) +
            (entry.get("superseded", false).asBool() ? " <span class=\"pill missing\">superseded</span>" : "") +
            "</div><div class=\"muted\">" + HtmlEscape(lane) +
            (reasonCode.empty() ? "" : " / " + HtmlEscape(reasonCode)) +
            " | " + HtmlEscape(actor) + " | " + HtmlEscape(timestamp) + "</div>";
    if (!suggested.empty() || !source.empty()) {
      html += "<div class=\"muted\">Detector suggestion: " +
              HtmlEscape(suggested.empty() ? "unknown" : suggested) +
              (source.empty() ? "" : " from " + HtmlEscape(source)) + "</div>";
    }
    if (!rationale.empty()) {
      html += "<div>" + HtmlEscape(TruncateForReviewHistory(rationale)) + "</div>";
    }
    const auto supersedes = entry.get("supersedes", "").asString();
    if (!supersedes.empty()) {
      html += "<div class=\"muted\">Supersedes: <code>" + HtmlEscape(supersedes) + "</code></div>";
    }
    html += "<details><summary>Raw review decision metadata</summary><pre>" +
            HtmlEscape(entry.get("raw_metadata", JsonCompactString(entry)).asString()) +
            "</pre></details></div>";
  }
  html += "</section>";
  return html;
}

std::string RenderReviewBundlePartial(const Json::Value& bundle) {
  const auto& item = bundle["item"];
  std::string html = "<div class=\"card\" " + RenderSelectableItemAttributes(item) + ">" +
                     RenderItemCardSummary(item);
  const auto reason = bundle.get("review_reason", "").asString();
  if (!reason.empty()) {
    const auto reasonCode = bundle.get("reason_code", "").asString();
    html += "<div class=\"review-reason muted\"><strong>Why this needs review:</strong> " +
            (reasonCode.empty() ? "" : "<code>" + HtmlEscape(reasonCode) + "</code> ") +
            HtmlEscape(reason);
    const auto decision = bundle.get("suggested_human_decision", "").asString();
    if (!decision.empty()) {
      html += "<div class=\"muted\">Suggested decision: " +
              HtmlEscape(decision) + "</div>";
    }
    html += "</div>";
  }
  html += RenderEvidenceSummaryPartial(bundle["evidence"]);
  html += "</div>";
  return html;
}

std::string RenderCheckbox(const std::string& name, const std::string& value,
                           bool checked) {
  return "<label><input type=\"checkbox\" name=\"" + HtmlEscape(name) +
         "\" value=\"" + HtmlEscape(value) + "\" " +
         (checked ? "checked" : "") + " /> " + HtmlEscape(value) + "</label>";
}

std::string JoinStrings(const std::vector<std::string>& values,
                        const std::string& separator) {
  std::ostringstream out;
  for (size_t i = 0; i < values.size(); ++i) {
    if (i > 0) {
      out << separator;
    }
    out << values[i];
  }
  return out.str();
}

std::string JsonStringField(const Json::Value& value, const std::string& key) {
  if (!value.isObject() || !value.isMember(key) || value[key].isNull()) {
    return "";
  }
  return Trim(value[key].asString());
}

bool JsonBoolField(const Json::Value& value, const std::string& key) {
  return value.isObject() && value.isMember(key) && value[key].asBool();
}

bool ReadJsonFile(const std::filesystem::path& path, Json::Value& value);

Json::Value MakeError(const std::string& code, const std::string& message) {
  Json::Value out(Json::objectValue);
  out["error"] = message;
  out["error_code"] = code;
  return out;
}

std::string SafeFileToken(const std::string& value) {
  std::string out;
  out.reserve(value.size());
  for (const unsigned char ch : value) {
    if (std::isalnum(ch) || ch == '-' || ch == '_' || ch == '.') {
      out.push_back(static_cast<char>(ch));
    } else {
      out.push_back('-');
    }
  }
  while (!out.empty() && out.front() == '-') {
    out.erase(out.begin());
  }
  while (!out.empty() && out.back() == '-') {
    out.pop_back();
  }
  return out.empty() ? "unknown" : out;
}

std::filesystem::path ReviewDecisionDraftPath(const std::filesystem::path& productRoot,
                                             const std::string& itemId,
                                             const std::string& actorAlias) {
  return productRoot / "_meta" / "review-decisions" / "drafts" /
      (SafeFileToken(itemId) + "-" + SafeFileToken(actorAlias) + ".json");
}

Json::Value MissingReviewDecisionDraft(const std::string& product,
                                       const std::string& itemId,
                                       const std::string& actorAlias) {
  Json::Value draft(Json::objectValue);
  draft["status"] = "missing";
  draft["exists"] = false;
  draft["empty"] = true;
  draft["product"] = product;
  draft["item_id"] = itemId;
  draft["actor_alias"] = actorAlias;
  draft["rationale"] = "";
  return draft;
}

Json::Value LoadReviewDecisionDraft(const std::filesystem::path& productRoot,
                                    const std::string& product,
                                    const std::string& itemId,
                                    const std::string& actorAlias) {
  auto draftPath = ReviewDecisionDraftPath(productRoot, itemId, actorAlias);
  if (!std::filesystem::exists(draftPath)) {
    const auto draftDir = productRoot / "_meta" / "review-decisions" / "drafts";
    const auto prefix = SafeFileToken(itemId) + "-";
    std::optional<std::filesystem::path> latestDraft;
    std::filesystem::file_time_type latestTime{};
    if (std::filesystem::exists(draftDir)) {
      for (const auto& entry : std::filesystem::directory_iterator(draftDir)) {
        if (!entry.is_regular_file()) {
          continue;
        }
        const auto filename = entry.path().filename().string();
        if (!StartsWith(filename, prefix) || entry.path().extension() != ".json") {
          continue;
        }
        const auto writeTime = entry.last_write_time();
        if (!latestDraft || writeTime > latestTime) {
          latestDraft = entry.path();
          latestTime = writeTime;
        }
      }
    }
    if (latestDraft) {
      draftPath = *latestDraft;
    }
  }
  Json::Value draft(Json::objectValue);
  if (!ReadJsonFile(draftPath, draft) || !draft.isObject()) {
    return MissingReviewDecisionDraft(product, itemId, actorAlias);
  }
  draft["exists"] = true;
  draft["empty"] = JsonStringField(draft, "rationale").empty();
  draft["path"] = std::filesystem::relative(draftPath, productRoot).generic_string();
  return draft;
}

std::string ReviewTimestampText(std::chrono::system_clock::time_point now) {
  const auto now_time = std::chrono::system_clock::to_time_t(now);
  std::tm tm_buf{};
#ifdef _WIN32
  gmtime_s(&tm_buf, &now_time);
#else
  gmtime_r(&now_time, &tm_buf);
#endif
  std::ostringstream out;
  out << std::put_time(&tm_buf, "%Y-%m-%dT%H:%M:%SZ");
  return out.str();
}

std::string ReviewTimestampFileToken(std::chrono::system_clock::time_point now) {
  const auto now_time = std::chrono::system_clock::to_time_t(now);
  std::tm tm_buf{};
#ifdef _WIN32
  gmtime_s(&tm_buf, &now_time);
#else
  gmtime_r(&now_time, &tm_buf);
#endif
  const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(
      now.time_since_epoch()).count() % 1000;
  std::ostringstream out;
  out << std::put_time(&tm_buf, "%Y%m%dT%H%M%S") << "-"
      << std::setw(3) << std::setfill('0') << millis << "Z";
  return out.str();
}

bool ReadJsonFile(const std::filesystem::path& path, Json::Value& value) {
  std::ifstream input(path);
  if (!input.is_open()) {
    return false;
  }
  Json::CharReaderBuilder builder;
  std::string errors;
  return Json::parseFromStream(builder, input, &value, &errors);
}

std::string JsonCompactString(const Json::Value& value) {
  Json::StreamWriterBuilder builder;
  builder["indentation"] = "";
  return Json::writeString(builder, value);
}

std::string TruncateForReviewHistory(const std::string& value) {
  constexpr size_t maxLength = 180;
  if (value.size() <= maxLength) {
    return value;
  }
  return value.substr(0, maxLength) + "...";
}

Json::Value BuildReviewDecisionHistory(const std::filesystem::path& productRoot,
                                       const std::string& product,
                                       const std::string& itemId) {
  Json::Value history(Json::objectValue);
  history["product"] = product;
  history["item_id"] = itemId;
  history["entries"] = Json::arrayValue;
  history["empty"] = true;

  const auto submittedDir = productRoot / "_meta" / "review-decisions" /
      "submitted" / SafeFileToken(itemId);
  if (!std::filesystem::exists(submittedDir)) {
    return history;
  }

  std::vector<Json::Value> entries;
  for (const auto& entry : std::filesystem::directory_iterator(submittedDir)) {
    if (!entry.is_regular_file() || entry.path().extension() != ".json") {
      continue;
    }
    Json::Value record(Json::objectValue);
    if (!ReadJsonFile(entry.path(), record) || !record.isObject()) {
      continue;
    }
    record["path"] = std::filesystem::relative(entry.path(), productRoot).generic_string();
    record["raw_metadata"] = JsonCompactString(record);
    entries.push_back(record);
  }

  std::sort(entries.begin(), entries.end(), [](const Json::Value& lhs, const Json::Value& rhs) {
    const auto lhsTime = lhs.get("submitted_at", lhs.get("created_at", "")).asString();
    const auto rhsTime = rhs.get("submitted_at", rhs.get("created_at", "")).asString();
    if (lhsTime == rhsTime) {
      return lhs.get("path", "").asString() < rhs.get("path", "").asString();
    }
    return lhsTime < rhsTime;
  });

  std::set<std::string> supersededPaths;
  for (const auto& entry : entries) {
    const auto supersedes = entry.get("supersedes", "").asString();
    if (!supersedes.empty()) {
      supersededPaths.insert(supersedes);
    }
  }

  for (auto entry : entries) {
    entry["superseded"] = supersededPaths.count(entry.get("path", "").asString()) > 0;
    history["entries"].append(entry);
  }
  history["empty"] = history["entries"].empty();
  return history;
}

void WriteJsonFile(const std::filesystem::path& path, const Json::Value& value) {
  std::filesystem::create_directories(path.parent_path());
  Json::StreamWriterBuilder builder;
  builder["indentation"] = "  ";
  std::ofstream out(path, std::ios::binary);
  if (!out.is_open()) {
    throw std::runtime_error("failed to open review decision file for write: " + path.generic_string());
  }
  out << Json::writeString(builder, value) << "\n";
}

void WriteTextFile(const std::filesystem::path& path, const std::string& value) {
  std::ofstream out(path, std::ios::binary);
  if (!out.is_open()) {
    throw std::runtime_error("failed to open file for write: " + path.generic_string());
  }
  out << value;
}

std::string UpsertFrontmatterScalar(std::string text,
                                    const std::string& key,
                                    const std::string& value) {
  const auto first = text.find("---");
  if (first != 0) {
    return text;
  }
  const auto end = text.find("\n---", 3);
  if (end == std::string::npos) {
    return text;
  }
  const auto keyPrefix = key + ":";
  auto lineStart = text.find('\n', first + 3);
  while (lineStart != std::string::npos && lineStart < end) {
    const auto contentStart = lineStart + 1;
    const auto lineEnd = text.find('\n', contentStart);
    if (contentStart < end && text.compare(contentStart, keyPrefix.size(), keyPrefix) == 0) {
      const auto replaceEnd = lineEnd == std::string::npos ? text.size() : lineEnd;
      text.replace(contentStart, replaceEnd - contentStart, keyPrefix + " " + value);
      return text;
    }
    lineStart = lineEnd;
  }
  text.insert(end + 1, keyPrefix + " " + value + "\n");
  return text;
}

std::string AppendWorklogLine(std::string text, const std::string& line) {
  const auto heading = text.find("\n# Worklog");
  if (heading == std::string::npos) {
    if (!text.empty() && text.back() != '\n') {
      text.push_back('\n');
    }
    text += "\n# Worklog\n\n" + line + "\n";
    return text;
  }
  const auto nextHeading = text.find("\n# ", heading + 1);
  const auto insertion = nextHeading == std::string::npos ? text.size() : nextHeading;
  const auto prefix = insertion > 0 && text[insertion - 1] == '\n' ? "" : "\n";
  text.insert(insertion, prefix + line + "\n");
  return text;
}

std::optional<kano::backlog_core::StateAction> ReviewActionForTransition(
    kano::backlog_core::ItemState currentState,
    kano::backlog_core::ItemState targetState) {
  using kano::backlog_core::ItemState;
  using kano::backlog_core::StateAction;
  if (currentState == ItemState::Review && targetState == ItemState::InProgress) {
    return StateAction::Reopen;
  }
  switch (targetState) {
    case ItemState::Proposed:
      return StateAction::Propose;
    case ItemState::Planned:
    case ItemState::Ready:
      return StateAction::Ready;
    case ItemState::InProgress:
      return StateAction::Start;
    case ItemState::Review:
      return StateAction::Review;
    case ItemState::Done:
      return StateAction::Done;
    case ItemState::Blocked:
      return StateAction::Block;
    case ItemState::Dropped:
      return StateAction::Drop;
    case ItemState::Duplicate:
    case ItemState::New:
      return std::nullopt;
  }
  return std::nullopt;
}

void ApplyTransitionToMarkdown(
    const std::filesystem::path& productRoot,
    const Json::Value& item,
    const kano::backlog_core::BacklogItem& transitioned) {
  const auto relativePath = item.get("path", "").asString();
  if (relativePath.empty()) {
    throw std::runtime_error("review decision item path is missing");
  }
  const auto itemPath = productRoot / relativePath;
  bool ok = false;
  std::string error;
  auto text = ReadTextFile(itemPath, ok, error);
  if (!ok) {
    throw std::runtime_error("failed to read item for review transition: " +
                             itemPath.generic_string());
  }
  text = UpsertFrontmatterScalar(
      std::move(text), "state", kano::backlog_core::to_string(transitioned.state));
  text = UpsertFrontmatterScalar(std::move(text), "updated", transitioned.updated);
  if (!transitioned.worklog.empty()) {
    text = AppendWorklogLine(std::move(text), transitioned.worklog.back());
  }
  WriteTextFile(itemPath, text);
}

std::filesystem::path UniqueJsonPath(std::filesystem::path path) {
  if (!std::filesystem::exists(path)) {
    return path;
  }
  const auto parent = path.parent_path();
  const auto stem = path.stem().string();
  const auto ext = path.extension().string();
  for (int i = 2; i < 1000; ++i) {
    auto candidate = parent / (stem + "-" + std::to_string(i) + ext);
    if (!std::filesystem::exists(candidate)) {
      return candidate;
    }
  }
  throw std::runtime_error("failed to allocate unique review decision path: " + path.generic_string());
}

bool ContainsToken(const std::vector<std::string>& tokens,
                   const std::string& value) {
  if (tokens.empty()) {
    return true;
  }
  const auto lowered = text::ToLower(value);
  for (const auto& token : tokens) {
    if (text::ToLower(token) == lowered) {
      return true;
    }
  }
  return false;
}

void AppendUnique(std::vector<std::string>& values, const std::string& value) {
  if (value.empty()) {
    return;
  }
  if (std::find(values.begin(), values.end(), value) == values.end()) {
    values.push_back(value);
  }
}

std::string StripInlineComment(const std::string& value) {
  bool quoted = false;
  char quote = '\0';
  for (size_t i = 0; i < value.size(); ++i) {
    const char ch = value[i];
    if (quoted) {
      if (ch == quote) {
        quoted = false;
      }
      continue;
    }
    if (ch == '"' || ch == '\'') {
      quoted = true;
      quote = ch;
      continue;
    }
    if (ch == '#') {
      return Trim(value.substr(0, i));
    }
  }
  return Trim(value);
}

std::string CleanListToken(std::string value) {
  value = StripInlineComment(Trim(value));
  while (!value.empty() && value.back() == ',') {
    value.pop_back();
    value = Trim(value);
  }
  value = NormalizeNullToken(Unquote(value));
  if (value == "[]" || value == "{}") {
    return "";
  }
  return value;
}

std::string NormalizeItemTypeName(const std::string& value) {
  const auto trimmed = Trim(value);
  const auto lowered = text::ToLower(trimmed);
  if (lowered == "initiative") return "Initiative";
  if (lowered == "epic") return "Epic";
  if (lowered == "feature") return "Feature";
  if (lowered == "userstory" || lowered == "user story" ||
      lowered == "user-story" || lowered == "story") {
    return "UserStory";
  }
  if (lowered == "task") return "Task";
  if (lowered == "subtask" || lowered == "sub-task" ||
      lowered == "sub_task") {
    return "SubTask";
  }
  if (lowered == "bug") return "Bug";
  if (lowered == "issue") return "Issue";
  return trimmed;
}

std::vector<std::string> ParseListValue(std::string value) {
  std::vector<std::string> result;
  value = StripInlineComment(Trim(value));
  if (value.empty() || value == "[]") {
    return result;
  }
  if (value.size() >= 2 && value.front() == '[' && value.back() == ']') {
    const auto inner = value.substr(1, value.size() - 2);
    std::stringstream stream(inner);
    std::string token;
    while (std::getline(stream, token, ',')) {
      AppendUnique(result, CleanListToken(token));
    }
    return result;
  }
  AppendUnique(result, CleanListToken(value));
  return result;
}

std::vector<std::string> ExtractFrontmatterList(const std::string& content,
                                                const std::string& key) {
  std::vector<std::string> result;
  const auto lines = SplitLines(content);
  if (lines.empty() || Trim(lines.front()) != "---") {
    return result;
  }

  bool inLinks = false;
  std::string activeList;
  for (size_t i = 1; i < lines.size(); ++i) {
    const auto raw = lines[i];
    const auto trimmed = Trim(raw);
    if (trimmed == "---") {
      break;
    }
    if (trimmed.empty()) {
      continue;
    }

    const auto firstNonSpace = raw.find_first_not_of(" \t");
    const size_t indent =
        firstNonSpace == std::string::npos ? 0 : firstNonSpace;
    const auto colon = trimmed.find(':');
    if (indent == 0 && colon != std::string::npos) {
      const auto currentKey = Trim(trimmed.substr(0, colon));
      inLinks = currentKey == "links";
      activeList.clear();
      if (currentKey == key) {
        activeList = key;
        for (const auto& value : ParseListValue(trimmed.substr(colon + 1))) {
          AppendUnique(result, value);
        }
      }
      continue;
    }

    if (colon != std::string::npos) {
      const auto currentKey = Trim(trimmed.substr(0, colon));
      if ((inLinks || currentKey == key) && currentKey == key) {
        activeList = key;
        for (const auto& value : ParseListValue(trimmed.substr(colon + 1))) {
          AppendUnique(result, value);
        }
        continue;
      }
      if (indent <= 2) {
        activeList.clear();
      }
    }

    if (activeList == key && StartsWith(trimmed, "-")) {
      auto value = Trim(trimmed.substr(1));
      for (const auto& parsed : ParseListValue(value)) {
        AppendUnique(result, parsed);
      }
    }
  }
  return result;
}

std::map<std::string, std::string> ExtractFrontmatterMap(
    const std::string& content,
    const std::string& key) {
  std::map<std::string, std::string> result;
  const auto lines = SplitLines(content);
  if (lines.empty() || Trim(lines.front()) != "---") {
    return result;
  }

  bool inMap = false;
  for (size_t i = 1; i < lines.size(); ++i) {
    const auto& raw = lines[i];
    const auto trimmed = Trim(raw);
    if (trimmed == "---") {
      break;
    }
    if (trimmed.empty()) {
      continue;
    }

    const auto firstNonSpace = raw.find_first_not_of(" \t");
    const size_t indent =
        firstNonSpace == std::string::npos ? 0 : firstNonSpace;
    const auto colon = trimmed.find(':');
    if (indent == 0 && colon != std::string::npos) {
      const auto currentKey = Trim(trimmed.substr(0, colon));
      inMap = currentKey == key;
      if (!inMap) {
        continue;
      }

      auto value = Trim(trimmed.substr(colon + 1));
      if (value.empty() || value == "{}") {
        continue;
      }
      if (value.size() >= 2 && value.front() == '{' && value.back() == '}') {
        std::stringstream stream(value.substr(1, value.size() - 2));
        std::string token;
        while (std::getline(stream, token, ',')) {
          const auto tokenTrimmed = Trim(token);
          const auto tokenColon = tokenTrimmed.find(':');
          if (tokenColon == std::string::npos) {
            continue;
          }
          const auto nestedKey =
              Trim(tokenTrimmed.substr(0, tokenColon));
          const auto nestedValue = NormalizeNullToken(
              Unquote(Trim(tokenTrimmed.substr(tokenColon + 1))));
          if (!nestedKey.empty() && !nestedValue.empty()) {
            result[nestedKey] = nestedValue;
          }
        }
      }
      continue;
    }

    if (!inMap || indent == 0 || colon == std::string::npos) {
      continue;
    }

    const auto nestedKey = Trim(trimmed.substr(0, colon));
    const auto nestedValue =
        NormalizeNullToken(Unquote(Trim(trimmed.substr(colon + 1))));
    if (!nestedKey.empty() && !nestedValue.empty()) {
      result[nestedKey] = nestedValue;
    }
  }

  return result;
}

size_t ParseSizeOrDefault(const std::string& value, const size_t fallback,
                          const size_t maximum) {
  if (Trim(value).empty()) {
    return fallback;
  }
  try {
    const auto parsed = static_cast<size_t>(std::stoull(value));
    return std::min(parsed, maximum);
  } catch (...) {
    return fallback;
  }
}

struct SavedViewDefinition {
  std::string id;
  std::string title;
  std::string description;
  std::string kobql;
};

const std::vector<SavedViewDefinition>& SavedViews() {
  static const std::vector<SavedViewDefinition> views = {
      {"ready-frontier", "Ready Frontier",
       "Ready items waiting for a human to approve, dispatch, or defer.",
       "state:Ready type:Initiative type:Feature type:UserStory type:Task type:SubTask type:Bug"},
      {"needs-review", "Needs Review",
       "Items waiting for a human to review delivered results.",
       "state:Review"},
      {"blocked-dirty", "Blocked/Dirty",
       "Items that cannot move forward without an explicit blocker decision.",
       "state:Blocked"},
      {"stale-drift", "Stale/Drift",
       "Active items that need an execution freshness check.",
       "state:InProgress"},
      {"evidence-gap", "Evidence Gap",
       "Reviewable items whose worklog or detail text lacks concrete evidence markers.",
       "state:Ready state:Review state:Done"}};
  return views;
}

Json::Value SavedViewToJson(const SavedViewDefinition& view) {
  Json::Value value(Json::objectValue);
  value["id"] = view.id;
  value["title"] = view.title;
  value["description"] = view.description;
  value["kobql"] = view.kobql;
  value["read_only"] = true;
  return value;
}

std::vector<std::string> TokenizeQuery(const std::string& query) {
  std::vector<std::string> tokens;
  std::string current;
  bool quoted = false;
  char quote = '\0';
  for (const char ch : query) {
    if (quoted) {
      if (ch == quote) {
        quoted = false;
      } else {
        current.push_back(ch);
      }
      continue;
    }
    if (ch == '"' || ch == '\'') {
      quoted = true;
      quote = ch;
      continue;
    }
    if (std::isspace(static_cast<unsigned char>(ch))) {
      if (!current.empty()) {
        tokens.push_back(current);
        current.clear();
      }
      continue;
    }
    current.push_back(ch);
  }
  if (!current.empty()) {
    tokens.push_back(current);
  }
  return tokens;
}

bool JsonStringContains(const Json::Value& value, const std::string& needle) {
  if (needle.empty()) {
    return true;
  }
  return text::ContainsCaseInsensitive(value.asString(), needle);
}

bool ContentContainsAny(const std::string& content,
                        const std::vector<std::string>& needles) {
  for (const auto& needle : needles) {
    if (text::ContainsCaseInsensitive(content, needle)) {
      return true;
    }
  }
  return false;
}

std::vector<std::string> ExtractWorklogLines(const std::string& content) {
  std::vector<std::string> lines;
  bool inWorklog = false;
  for (const auto& line : SplitLines(content)) {
    const auto trimmed = Trim(line);
    if (trimmed == "## Worklog") {
      inWorklog = true;
      continue;
    }
    if (inWorklog && StartsWith(trimmed, "## ")) {
      break;
    }
    if (inWorklog && !trimmed.empty()) {
      lines.push_back(trimmed);
    }
  }
  return lines;
}

std::string ExtractAgent(const std::string& line) {
  static const std::regex agentPattern(R"(\[agent=([^\]]+)\])");
  std::smatch match;
  if (std::regex_search(line, match, agentPattern) && match.size() > 1) {
    return match[1].str();
  }
  return "unknown";
}

std::string ExtractTimestamp(const std::string& line) {
  static const std::regex timestampPattern(R"(^([0-9]{4}-[0-9]{2}-[0-9]{2}(?: [0-9]{2}:[0-9]{2})?))");
  std::smatch match;
  if (std::regex_search(line, match, timestampPattern) && match.size() > 1) {
    return match[1].str();
  }
  return "";
}

std::string InferEventKind(const std::string& line) {
  if (text::ContainsCaseInsensitive(line, "State:")) {
    return "state-transition";
  }
  if (text::ContainsCaseInsensitive(line, "Artifact attached")) {
    return "artifact";
  }
  if (ContentContainsAny(line, {"test", "validation", "PASS", "FAIL", "quick-test", "build"})) {
    return "validation";
  }
  if (ContentContainsAny(line, {"blocked", "blocker"})) {
    return "blocked";
  }
  if (ContentContainsAny(line, {"work order", "handoff", "dispatch"})) {
    return "work-order";
  }
  return "worklog";
}

std::string InferRunState(const Json::Value& item, const std::string& lastEventKind) {
  const auto state = text::ToLower(item["state"].asString());
  if (state == "inprogress" || state == "active") {
    return lastEventKind == "blocked" ? "blocked" : "active";
  }
  if (state == "blocked") {
    return "blocked";
  }
  if (state == "review") {
    return "review";
  }
  if (state == "done" || state == "dropped" || state == "closed") {
    return "complete";
  }
  if (state == "ready") {
    return "queued";
  }
  return "unknown";
}

Json::Value MakeValidationCheck(const std::string& name,
                                const std::string& status,
                                const std::string& evidence) {
  Json::Value check(Json::objectValue);
  check["name"] = name;
  check["status"] = status;
  check["evidence"] = evidence;
  return check;
}

Json::Value BuildEvidenceSummary(const Json::Value& item) {
  const auto content = item.get("content", "").asString();
  const auto combined = item["id"].asString() + "\n" + item["title"].asString() + "\n" + content;

  const bool hasArtifact = ContentContainsAny(combined, {"Artifact attached", "artifacts/", "artifact"});
  const bool hasValidation = ContentContainsAny(combined, {"validation", "test", "quick-test", "build-dev", "build-release", "PASS", "FAIL"});
  const bool hasCommit = ContentContainsAny(combined, {"commit", "git hash", "revision"});
  const bool hasDeploy = ContentContainsAny(combined, {"deploy", "deployment", "Jenkins", "GitHub Release", "release asset", "Pages"});
  const bool hasWorkOrder = ContentContainsAny(combined, {"work order", "handoff", "agent run", "dispatch"});

  Json::Value summary(Json::objectValue);
  summary["score"] = static_cast<Json::UInt64>(
      (hasArtifact ? 1 : 0) + (hasValidation ? 1 : 0) + (hasCommit ? 1 : 0) +
      (hasDeploy ? 1 : 0) + (hasWorkOrder ? 1 : 0));
  summary["complete"] = summary["score"].asUInt64() >= 2;
  summary["signals"]["artifact"] = hasArtifact;
  summary["signals"]["validation"] = hasValidation;
  summary["signals"]["commit"] = hasCommit;
  summary["signals"]["deployment"] = hasDeploy;
  summary["signals"]["work_order"] = hasWorkOrder;

  summary["missing"] = Json::arrayValue;
  if (!hasArtifact) summary["missing"].append("artifact");
  if (!hasValidation) summary["missing"].append("validation");
  if (!hasCommit) summary["missing"].append("commit");
  if (!hasWorkOrder) summary["missing"].append("work_order");

  const auto checkState = [&combined](const std::vector<std::string>& blockedTerms,
                                      const std::vector<std::string>& failedTerms,
                                      bool passedSignal) {
    if (ContentContainsAny(combined, blockedTerms)) {
      return "blocked";
    }
    if (ContentContainsAny(combined, failedTerms)) {
      return "failed";
    }
    return passedSignal ? "passed" : "not-run";
  };
  Json::Value matrix(Json::arrayValue);
  matrix.append(MakeValidationCheck(
      "build",
      checkState({"build blocked", "build: blocked", "build is blocked"},
                 {"build failed", "build: FAIL"},
                 ContentContainsAny(combined, {"build", "build-dev", "build-release"})),
      "Matched build terms in item body/worklog"));
  matrix.append(MakeValidationCheck(
      "test",
      checkState({"test blocked", "tests blocked", "quick-test blocked",
                  "validation blocked", "test: blocked"},
                 {"test failed", "quick-test failed", "FAIL"},
                 ContentContainsAny(combined, {"test", "quick-test", "PASS"})),
      "Matched test terms in item body/worklog"));
  matrix.append(MakeValidationCheck(
      "deployment",
      checkState({"deploy blocked", "deployment blocked", "deployment: blocked"},
                 {"deploy failed", "deployment failed"},
                 hasDeploy),
      "Matched deployment/release terms in item body/worklog"));
  summary["validation_matrix"] = matrix;

  return summary;
}

Json::Value MakeArray(const std::vector<std::string>& values) {
  Json::Value out(Json::arrayValue);
  for (const auto& value : values) {
    out.append(value);
  }
  return out;
}

Json::Value MakeIndexEvent(const std::string& code,
                           const std::string& message) {
  Json::Value event(Json::objectValue);
  event["code"] = code;
  event["message"] = message;
  return event;
}

Json::Value MakeExactDetailIndexDiagnostics(const std::string& product,
                                            const std::string& itemId) {
  Json::Value diagnostics(Json::objectValue);
  diagnostics["schema"] = "kob.backboard.index_diagnostics.v1";
  diagnostics["read_model"] = "exact_item_detail";
  diagnostics["product"] = product;
  diagnostics["item_id"] = itemId;
  diagnostics["used_index"] = false;
  diagnostics["fallback_used"] = false;
  diagnostics["status"] = "not_attempted";
  diagnostics["index_ref"] = "product-cache/index/backlog.db";
  diagnostics["events"] = Json::arrayValue;
  return diagnostics;
}

void AppendIndexEvent(Json::Value& diagnostics,
                      const std::string& code,
                      const std::string& message) {
  diagnostics["events"].append(MakeIndexEvent(code, message));
}

bool PathIsInsideRoot(const std::filesystem::path& path,
                      const std::filesystem::path& root) {
  std::error_code ec;
  const auto normalizedPath = std::filesystem::weakly_canonical(path, ec);
  if (ec) {
    return false;
  }
  const auto normalizedRoot = std::filesystem::weakly_canonical(root, ec);
  if (ec) {
    return false;
  }
  const auto relative = std::filesystem::relative(normalizedPath, normalizedRoot, ec);
  if (ec || relative.empty() || relative.is_absolute()) {
    return false;
  }
  for (const auto& component : relative) {
    if (component == "..") {
      return false;
    }
  }
  return true;
}

Json::Value MakeLogicalRef(const std::string& product,
                           const std::string& itemId = "",
                           const std::string& adrId = "",
                           const std::string& evidenceId = "",
                           const std::string& topicId = "") {
  Json::Value ref(Json::objectValue);
  ref["product"] = product;
  if (!itemId.empty()) {
    ref["item_id"] = itemId;
  }
  if (!adrId.empty()) {
    ref["adr_id"] = adrId;
  }
  if (!evidenceId.empty()) {
    ref["evidence_id"] = evidenceId;
  }
  if (!topicId.empty()) {
    ref["topic_id"] = topicId;
  }
  return ref;
}

std::string ProductItemKey(const std::string& product,
                           const std::string& id) {
  return product + "\n" + id;
}

std::optional<std::string> ProductMapNodeTypeForItemType(
    const std::string& type) {
  if (type == "Theme") return "vision";
  if (type == "Initiative") return "initiative";
  if (type == "Epic") return "epic";
  if (type == "Feature") return "feature";
  if (type == "Topic") return "topic";
  if (type == "UserStory" || type == "Task" || type == "SubTask" ||
      type == "Bug" || type == "Issue") {
    return "work_order";
  }
  if (type == "ADR") return "adr";
  return std::nullopt;
}

std::string ProductMapNodeId(const std::string& nodeType,
                             const std::string& id) {
  return nodeType + ":" + id;
}

std::string ProductMapNodeIdForItem(const Json::Value& item) {
  const auto nodeType =
      ProductMapNodeTypeForItemType(item.get("type", "").asString());
  if (!nodeType.has_value()) {
    return "";
  }
  const auto id = item.get("id", "").asString();
  if (id.empty()) {
    return "";
  }
  return ProductMapNodeId(*nodeType, id);
}

void AppendUniqueJson(Json::Value& array, const Json::Value& value) {
  if (!array.isArray()) {
    array = Json::arrayValue;
  }
  const auto encoded = JsonCompactString(value);
  for (const auto& existing : array) {
    if (JsonCompactString(existing) == encoded) {
      return;
    }
  }
  array.append(value);
}

void AppendNavigationRef(Json::Value& navigation,
                         const std::string& key,
                         const Json::Value& ref) {
  if (!navigation.isObject()) {
    navigation = Json::objectValue;
  }
  AppendUniqueJson(navigation[key], ref);
}

Json::Value ProductMapDiagnostic(const std::string& code,
                                 const std::string& target,
                                 const std::string& message,
                                 const std::vector<Json::Value>& evidenceRefs = {}) {
  Json::Value diagnostic(Json::objectValue);
  diagnostic["code"] = code;
  diagnostic["target"] = target;
  diagnostic["message"] = message;
  diagnostic["evidence_refs"] = Json::arrayValue;
  for (const auto& ref : evidenceRefs) {
    AppendUniqueJson(diagnostic["evidence_refs"], ref);
  }
  return diagnostic;
}

Json::Value NormalizeNavigation(Json::Value navigation) {
  if (!navigation.isObject()) {
    navigation = Json::objectValue;
  }
  for (const auto& key : {"adr_refs", "evidence_refs", "related_item_refs",
                         "topic_refs", "diagnostics"}) {
    if (!navigation.isMember(key) || !navigation[key].isArray()) {
      navigation[key] = Json::arrayValue;
    }
  }
  return navigation;
}

bool NavigationHasContent(const Json::Value& navigation) {
  if (!navigation.isObject()) {
    return false;
  }
  for (const auto& key : {"adr_refs", "evidence_refs", "related_item_refs",
                         "topic_refs", "diagnostics"}) {
    if (navigation.isMember(key) && navigation[key].isArray() &&
        !navigation[key].empty()) {
      return true;
    }
  }
  return false;
}

Json::Value ProductMapEvidenceNode(const std::string& product,
                                   const std::string& evidenceId,
                                   const std::string& title) {
  Json::Value node(Json::objectValue);
  node["id"] = ProductMapNodeId("evidence", evidenceId);
  node["node_type"] = "evidence";
  node["title"] = title.empty() ? evidenceId : title;
  node["summary"] = "Evidence record linked by durable Product Map refs.";
  node["ref"] = MakeLogicalRef(product, evidenceId, "", evidenceId);
  node["evidence_refs"] = Json::arrayValue;
  return node;
}

Json::Value ProductMapNode(const Json::Value& item,
                           const std::string& nodeType) {
  const auto product = item.get("product", "").asString();
  const auto id = item.get("id", "").asString();
  Json::Value node(Json::objectValue);
  node["id"] = ProductMapNodeId(nodeType, id);
  node["node_type"] = nodeType;
  node["title"] = item.get("title", id).asString();
  node["summary"] = "Backboard navigation record for " + id;
  if (nodeType == "adr") {
    node["ref"] = MakeLogicalRef(product, "", id);
  } else if (nodeType == "topic") {
    node["ref"] = MakeLogicalRef(product, "", "", "", id);
  } else {
    node["ref"] = MakeLogicalRef(product, id);
  }
  node["evidence_refs"] = Json::arrayValue;
  for (const auto& evidence : item["evidence_refs"]) {
    const auto evidenceId = evidence.asString();
    if (!evidenceId.empty()) {
      node["evidence_refs"].append(MakeLogicalRef(product, evidenceId));
    }
  }
  return node;
}

Json::Value ProductMapEdge(const std::string& from,
                           const std::string& to,
                           const std::string& edgeType,
                           const Json::Value& sourceRef) {
  Json::Value edge(Json::objectValue);
  edge["from"] = from;
  edge["to"] = to;
  edge["edge_type"] = edgeType;
  edge["source_ref"] = sourceRef;
  return edge;
}

const std::set<std::string>& FeatureEvolutionEventTypes() {
  static const std::set<std::string> eventTypes = {
      "idea", "decision", "rejected_option", "spike",
      "implementation_version", "validation", "incident", "migration",
      "current_state", "debt", "revisit_condition"};
  return eventTypes;
}

const std::set<std::string>& FeatureEvolutionRelationshipTypes() {
  static const std::set<std::string> relationshipTypes = {
      "led_to", "rejected_by", "superseded_by", "validated_by",
      "invalidated_by", "implemented_by", "motivated_by"};
  return relationshipTypes;
}

std::string FeatureEvolutionTarget(const std::string& product,
                                   const std::string& id) {
  if (product.empty()) {
    return id;
  }
  if (id.empty()) {
    return product;
  }
  return product + ":" + id;
}

std::string FeatureEvolutionSourceId(const std::filesystem::path& path) {
  const auto stem = path.stem().string();
  return stem.empty() ? SafeFileToken(path.filename().string()) : SafeFileToken(stem);
}

std::vector<std::filesystem::path> JsonFilesUnderRoots(
    const std::vector<std::filesystem::path>& roots) {
  std::vector<std::filesystem::path> files;
  for (const auto& root : roots) {
    if (!std::filesystem::exists(root) || !std::filesystem::is_directory(root)) {
      continue;
    }
    for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
      if (entry.is_regular_file() && entry.path().extension() == ".json") {
        files.push_back(entry.path());
      }
    }
  }
  std::sort(files.begin(), files.end());
  return files;
}

std::vector<std::filesystem::path> FeatureEvolutionEventCandidateFiles(
    const std::filesystem::path& productRoot) {
  return JsonFilesUnderRoots({
      productRoot / "product-memory" / "feature-evolution",
      productRoot / "_meta" / "product-memory" / "feature-evolution"});
}

std::vector<std::filesystem::path> DesignHistoryGraphCandidateFiles(
    const std::filesystem::path& productRoot) {
  return JsonFilesUnderRoots({
      productRoot / "product-memory" / "design-history",
      productRoot / "_meta" / "product-memory" / "design-history"});
}

Json::Value FeatureEvolutionDiagnostic(
    const std::string& code,
    const std::string& target,
    const std::string& message,
    const Json::Value& ref = Json::Value(Json::nullValue)) {
  Json::Value diagnostic(Json::objectValue);
  diagnostic["code"] = code;
  diagnostic["target"] = target;
  diagnostic["message"] = message;
  if (ref.isObject()) {
    diagnostic["ref"] = ref;
  }
  return diagnostic;
}

std::string FeatureEvolutionRefId(const Json::Value& ref) {
  for (const auto& key : {"item_id", "adr_id", "evidence_id", "topic_id", "uid",
                         "event_id"}) {
    if (ref.isObject() && ref.isMember(key) && !ref[key].asString().empty()) {
      return ref[key].asString();
    }
  }
  return "";
}

Json::Value FeatureEvolutionLogicalRef(Json::Value ref,
                                       const std::string& fallbackProduct) {
  if (!ref.isObject()) {
    return Json::Value(Json::objectValue);
  }
  Json::Value clean(Json::objectValue);
  clean["product"] = ref.get("product", fallbackProduct).asString().empty()
      ? fallbackProduct
      : ref.get("product", fallbackProduct).asString();
  for (const auto& key : {"item_id", "adr_id", "evidence_id", "topic_id", "uid"}) {
    if (ref.isMember(key) && !ref[key].asString().empty()) {
      clean[key] = ref[key].asString();
    }
  }
  return clean;
}

Json::Value FeatureEvolutionEventRef(const std::string& product,
                                     const std::string& eventId) {
  Json::Value ref(Json::objectValue);
  ref["product"] = product;
  ref["event_id"] = eventId;
  return ref;
}

bool FeatureEvolutionRefMatchesFeature(const Json::Value& ref,
                                       const std::string& fallbackProduct,
                                       const std::string& product,
                                       const std::string& featureId) {
  if (featureId.empty()) {
    return true;
  }
  if (!ref.isObject()) {
    return false;
  }
  const auto refProduct = ref.get("product", fallbackProduct).asString();
  if (!product.empty() && !refProduct.empty() && refProduct != product) {
    return false;
  }
  return FeatureEvolutionRefId(ref) == featureId;
}

std::set<std::string> FeatureEvolutionNodeAliases(const std::string& product,
                                                  const std::string& featureId,
                                                  const std::set<std::string>& eventIds) {
  std::set<std::string> aliases;
  if (!featureId.empty()) {
    aliases.insert(featureId);
    aliases.insert("feature:" + featureId);
    aliases.insert("item:" + featureId);
    aliases.insert(FeatureEvolutionTarget(product, featureId));
  }
  for (const auto& eventId : eventIds) {
    aliases.insert(eventId);
    aliases.insert("event:" + eventId);
    aliases.insert("feature_event:" + eventId);
    aliases.insert("feature-evolution:" + eventId);
    aliases.insert(FeatureEvolutionTarget(product, eventId));
  }
  return aliases;
}

bool FeatureEvolutionRelationTouchesAliases(const Json::Value& edge,
                                            const std::set<std::string>& aliases) {
  const auto from = edge.get("from", "").asString();
  const auto to = edge.get("to", "").asString();
  return aliases.count(from) > 0 || aliases.count(to) > 0;
}

bool FeatureEvolutionRelationTouchesEvent(const Json::Value& edge,
                                          const std::string& eventId) {
  const std::set<std::string> aliases = {
      eventId, "event:" + eventId, "feature_event:" + eventId,
      "feature-evolution:" + eventId};
  return aliases.count(edge.get("from", "").asString()) > 0 ||
         aliases.count(edge.get("to", "").asString()) > 0;
}

struct VersionGoalLedgerSource {
  std::string product;
  std::string targetVersion;
  std::string sourceId;
  Json::Value ledger;
};

const std::vector<std::string>& VersionGoalStatuses() {
  static const std::vector<std::string> statuses = {
      "Done", "Implemented/Unverified", "Partial", "Deferred", "Cut",
      "Blocked", "At Risk", "Unknown"};
  return statuses;
}

std::string NormalizeVersionGoalStatus(const std::string& status) {
  const auto lowered = text::ToLower(Trim(status));
  if (lowered == "done") return "Done";
  if (lowered == "implemented/unverified" ||
      lowered == "implemented-unverified" ||
      lowered == "implemented unverified") {
    return "Implemented/Unverified";
  }
  if (lowered == "partial") return "Partial";
  if (lowered == "deferred") return "Deferred";
  if (lowered == "cut") return "Cut";
  if (lowered == "blocked") return "Blocked";
  if (lowered == "at risk" || lowered == "at-risk" || lowered == "risk") {
    return "At Risk";
  }
  return "Unknown";
}

bool IsClosedTicketState(const std::string& state) {
  const auto lowered = text::ToLower(Trim(state));
  return lowered == "done" || lowered == "closed";
}

bool IsBlockedTicketState(const std::string& state) {
  const auto lowered = text::ToLower(Trim(state));
  return lowered == "blocked";
}

bool IsStaleEvidenceQuality(const std::string& quality) {
  const auto lowered = text::ToLower(Trim(quality));
  return lowered == "stale" || lowered == "contradicting";
}

std::string VersionGoalRefKind(const Json::Value& ref) {
  if (ref.isMember("item_id") && !ref["item_id"].asString().empty()) {
    return "item";
  }
  if (ref.isMember("adr_id") && !ref["adr_id"].asString().empty()) {
    return "adr";
  }
  if (ref.isMember("evidence_id") && !ref["evidence_id"].asString().empty()) {
    return "evidence";
  }
  if (ref.isMember("topic_id") && !ref["topic_id"].asString().empty()) {
    return "topic";
  }
  if (ref.isMember("uid") && !ref["uid"].asString().empty()) {
    return "uid";
  }
  return "unknown";
}

std::string VersionGoalRefId(const Json::Value& ref) {
  for (const auto& key : {"item_id", "adr_id", "evidence_id", "topic_id", "uid"}) {
    if (ref.isMember(key) && !ref[key].asString().empty()) {
      return ref[key].asString();
    }
  }
  return "";
}

std::string VersionGoalRefTarget(const Json::Value& ref,
                                 const std::string& fallbackProduct) {
  const auto product = ref.get("product", fallbackProduct).asString();
  const auto id = VersionGoalRefId(ref);
  if (product.empty()) {
    return id;
  }
  if (id.empty()) {
    return product;
  }
  return product + ":" + id;
}

Json::Value VersionGoalDiagnostic(const std::string& code,
                                  const std::string& goalId,
                                  const std::string& target,
                                  const std::string& message,
                                  const Json::Value& ref = Json::Value(Json::nullValue)) {
  Json::Value diagnostic(Json::objectValue);
  diagnostic["code"] = code;
  diagnostic["goal_id"] = goalId;
  diagnostic["target"] = target;
  diagnostic["message"] = message;
  if (ref.isObject()) {
    diagnostic["ref"] = ref;
  }
  return diagnostic;
}

std::string VersionGoalSliceForTarget(const std::string& targetVersion,
                                      size_t targetIndex) {
  const auto lowered = text::ToLower(Trim(targetVersion));
  if (lowered == "current" || lowered.find("current") != std::string::npos) {
    return "current";
  }
  if (lowered == "next" || lowered.find("next") != std::string::npos) {
    return "next";
  }
  if (lowered == "future" || lowered.find("future") != std::string::npos ||
      lowered.find("later") != std::string::npos) {
    return "future";
  }
  if (targetIndex == 0) {
    return "current";
  }
  if (targetIndex == 1) {
    return "next";
  }
  return "future";
}

std::vector<std::filesystem::path> VersionGoalLedgerCandidateFiles(
    const std::filesystem::path& productRoot) {
  std::vector<std::filesystem::path> files;
  const std::vector<std::filesystem::path> roots = {
      productRoot / "roadmap",
      productRoot / "version-goals",
      productRoot / "_meta" / "version-goals"};
  for (const auto& root : roots) {
    if (!std::filesystem::exists(root) || !std::filesystem::is_directory(root)) {
      continue;
    }
    for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
      if (entry.is_regular_file() && entry.path().extension() == ".json") {
        files.push_back(entry.path());
      }
    }
  }
  std::sort(files.begin(), files.end());
  return files;
}

std::string VersionGoalSourceId(const std::filesystem::path& path) {
  const auto stem = path.stem().string();
  return stem.empty() ? SafeFileToken(path.filename().string()) : SafeFileToken(stem);
}

Json::Value VersionGoalLogicalRef(Json::Value ref,
                                  const std::string& fallbackProduct) {
  if (!ref.isObject()) {
    return Json::Value(Json::objectValue);
  }
  Json::Value clean(Json::objectValue);
  clean["product"] = ref.get("product", fallbackProduct).asString().empty()
      ? fallbackProduct
      : ref.get("product", fallbackProduct).asString();
  for (const auto& key : {"item_id", "adr_id", "evidence_id", "topic_id", "uid"}) {
    if (ref.isMember(key) && !ref[key].asString().empty()) {
      clean[key] = ref[key].asString();
    }
  }
  return clean;
}

const std::vector<std::string>& DecisionRadarCategories() {
  static const std::vector<std::string> categories = {
      "active", "superseded", "stale", "revisit_needed",
      "evidence_challenged"};
  return categories;
}

std::string NormalizeDecisionStatus(const std::string& status) {
  const auto lowered = text::ToLower(Trim(status));
  if (lowered == "accepted" || lowered == "active") return "accepted";
  if (lowered == "rejected") return "rejected";
  if (lowered == "superseded") return "superseded";
  if (lowered == "revisit_needed" || lowered == "revisit-needed" ||
      lowered == "revisit needed") {
    return "revisit_needed";
  }
  if (lowered == "stale") return "stale";
  return status.empty() ? "metadata_gap" : lowered;
}

Json::Value DecisionRadarDiagnostic(
    const std::string& code,
    const std::string& adrId,
    const std::string& target,
    const std::string& message,
    const Json::Value& ref = Json::Value(Json::nullValue)) {
  Json::Value diagnostic(Json::objectValue);
  diagnostic["code"] = code;
  diagnostic["adr_id"] = adrId;
  diagnostic["target"] = target;
  diagnostic["message"] = message;
  if (ref.isObject()) {
    diagnostic["ref"] = ref;
  }
  return diagnostic;
}

std::string DecisionRadarTarget(const std::string& product,
                                const std::string& id) {
  if (product.empty()) {
    return id;
  }
  if (id.empty()) {
    return product;
  }
  return product + ":" + id;
}

bool JsonStringArrayContains(const Json::Value& array,
                             const std::string& value) {
  if (!array.isArray()) {
    return false;
  }
  for (const auto& entry : array) {
    if (entry.asString() == value) {
      return true;
    }
  }
  return false;
}

void AppendDecisionCategory(Json::Value& row, const std::string& category) {
  if (!row["categories"].isArray()) {
    row["categories"] = Json::arrayValue;
  }
  if (!JsonStringArrayContains(row["categories"], category)) {
    row["categories"].append(category);
  }
}

std::string DecisionRadarPrimaryStatus(const Json::Value& row) {
  for (const auto& category :
       {"revisit_needed", "stale", "superseded", "evidence_challenged",
        "active"}) {
    if (JsonStringArrayContains(row["categories"], category)) {
      return category;
    }
  }
  return "unknown";
}

std::string DecisionRadarSignalText(const Json::Value& row) {
  const auto primary = row.get("radar_status", "unknown").asString();
  if (primary == "revisit_needed") {
    return "ADR lifecycle status says the revisit condition needs human review.";
  }
  if (primary == "stale") {
    return "ADR lifecycle status or content marks the decision as stale.";
  }
  if (primary == "superseded") {
    return "Decision has a supersession status or superseded-by ref.";
  }
  if (primary == "evidence_challenged") {
    return "Linked evidence is missing, unresolved, or incomplete.";
  }
  if (primary == "active") {
    return "Decision is active with resolved evidence in the selected scope.";
  }
  return "Decision status is not enough to classify without human review.";
}

std::string DecisionRadarActionText(const Json::Value& row) {
  const auto primary = row.get("radar_status", "unknown").asString();
  if (primary == "revisit_needed") {
    return "Review the revisit condition and decide whether to keep, revise, supersede, or open separately tracked follow-up work.";
  }
  if (primary == "stale") {
    return "Review stale assumptions before relying on this decision for Product Map or roadmap planning.";
  }
  if (primary == "superseded") {
    return "Verify the supersession target and prefer the active decision when reviewing impacted features.";
  }
  if (primary == "evidence_challenged") {
    return "Verify or attach supporting evidence before treating this ADR as evidence-backed.";
  }
  if (primary == "active") {
    return "No immediate action; keep this decision under normal review cadence.";
  }
  return "Inspect ADR lifecycle metadata and fill missing decision fields if the decision remains relevant.";
}

Json::Value DecisionRadarRowsForItem(const Json::Value& radar,
                                     const Json::Value& item) {
  Json::Value rows(Json::arrayValue);
  const auto product = item.get("product", "").asString();
  const auto id = item.get("id", "").asString();
  if (product.empty() || id.empty()) {
    return rows;
  }
  for (const auto& row : radar["rows"]) {
    for (const auto& ref : row["affected_refs"]) {
      if (ref.get("product", "").asString() == product &&
          ref.get("item_id", "").asString() == id) {
        AppendUniqueJson(rows, row);
        break;
      }
    }
  }
  return rows;
}

Json::Value DecisionRadarAdrRefsForRows(const Json::Value& rows) {
  Json::Value refs(Json::arrayValue);
  for (const auto& row : rows) {
    if (row["adr_ref"].isObject()) {
      AppendUniqueJson(refs, row["adr_ref"]);
    }
  }
  return refs;
}

Json::Value MakeEvidenceItem(const ItemRecord& item) {
  Json::Value value(Json::objectValue);
  value["id"] = item.id;
  value["title"] = item.title;
  value["state"] = item.state;
  value["content"] = item.rawContent;
  return value;
}

std::string NormalizeSectionName(const std::string& value) {
  auto name = text::ToLower(Trim(value));
  while (!name.empty() && name.back() == ':') {
    name.pop_back();
    name = Trim(name);
  }
  if (name == "risks / dependencies") {
    return "risks";
  }
  return name;
}

std::string ExtractMarkdownBody(const std::string& content) {
  const auto lines = SplitLines(content);
  if (lines.empty() || Trim(lines.front()) != "---") {
    return content;
  }

  size_t bodyStart = 0;
  bool foundEnd = false;
  for (size_t i = 1; i < lines.size(); ++i) {
    if (Trim(lines[i]) == "---") {
      bodyStart = i + 1;
      foundEnd = true;
      break;
    }
  }
  if (!foundEnd || bodyStart >= lines.size()) {
    return "";
  }

  std::ostringstream out;
  for (size_t i = bodyStart; i < lines.size(); ++i) {
    if (i > bodyStart) {
      out << "\n";
    }
    out << lines[i];
  }
  return out.str();
}

struct ReviewSection {
  std::string key;
  std::string title;
  std::string body;
};

std::vector<ReviewSection> ExtractReviewSections(const std::string& content) {
  const std::set<std::string> wanted = {
      "context", "goal", "acceptance criteria", "risks", "worklog"};

  std::vector<ReviewSection> sections;
  ReviewSection current;
  bool capturing = false;
  auto flush = [&]() {
    if (!capturing) {
      return;
    }
    current.body = Trim(current.body);
    if (!current.body.empty()) {
      sections.push_back(current);
    }
    current = ReviewSection{};
    capturing = false;
  };

  for (const auto& line : SplitLines(ExtractMarkdownBody(content))) {
    const auto trimmed = Trim(line);
    if (StartsWith(trimmed, "#")) {
      flush();
      const auto titleStart = trimmed.find_first_not_of('#');
      if (titleStart == std::string::npos) {
        continue;
      }
      const auto title = Trim(trimmed.substr(titleStart));
      const auto key = NormalizeSectionName(title);
      if (wanted.count(key) > 0) {
        current.key = key;
        current.title = title;
        current.body.clear();
        capturing = true;
      }
      continue;
    }
    if (!capturing) {
      continue;
    }
    if (!current.body.empty()) {
      current.body += "\n";
    }
    current.body += line;
  }
  flush();
  return sections;
}

std::string PillClass(const std::string& value) {
  const auto lowered = text::ToLower(Trim(value));
  if (lowered == "passed") {
    return "passed";
  }
  if (lowered == "failed") {
    return "failed";
  }
  if (lowered == "blocked") {
    return "blocked";
  }
  if (lowered == "not-run" || lowered == "unknown") {
    return "missing";
  }
  return "";
}

std::string RenderPill(const std::string& value) {
  return "<span class=\"pill " + PillClass(value) + "\">" +
         HtmlEscape(value.empty() ? "unknown" : value) + "</span>";
}

bool IsEmptyLikeString(const std::string& value) {
  const auto lowered = text::ToLower(Trim(value));
  return lowered.empty() || lowered == "~" || lowered == "null" ||
         lowered == "none" || lowered == "{}" || lowered == "[]";
}

std::string AssignmentExternalValue(const ItemRecord& item,
                                    const std::string& key) {
  const auto entry = item.external.find(key);
  return entry == item.external.end() ? "" : entry->second;
}

bool IsInheritedProductAssignmentSource(const std::string& source) {
  return StartsWith(Trim(source), "inherited:product.");
}

bool MatchesAssignmentAlias(const std::vector<std::string>& aliases,
                            const std::string& value) {
  if (IsEmptyLikeString(value)) {
    return false;
  }
  const auto normalizedValue = text::ToLower(Trim(value));
  return std::any_of(aliases.begin(), aliases.end(),
                     [&](const std::string& alias) {
                       return !IsEmptyLikeString(alias) &&
                              text::ToLower(Trim(alias)) == normalizedValue;
                     });
}

bool HasAssignmentFilters(const ItemQueryOptions& options) {
  return !options.assignees.empty() || !options.reviewers.empty() ||
         !options.assignmentCases.empty();
}

std::string RenderAssignmentFilteredEmptyState(
    const ItemQueryOptions& options, const std::string& fallbackText) {
  if (!HasAssignmentFilters(options)) {
    return "<div class=\"muted\">" + HtmlEscape(fallbackText) + "</div>";
  }
  return "<div class=\"assignment-empty-state\" role=\"status\"><strong>"
         "No items match the assignment filters.</strong><div class=\"muted\">"
         "Clear the assignee, reviewer, and assignment-case filters to restore "
         "the broader result set.</div><button class=\"btn\" type=\"button\" "
         "data-clear-assignment-filters>Clear assignment filters</button></div>";
}

bool MatchesAssignmentCase(const ItemRecord& item,
                           const std::string& assignmentCase) {
  const auto normalizedCase = text::ToLower(Trim(assignmentCase));
  const auto reviewer = AssignmentExternalValue(item, "reviewer");
  if (normalizedCase == "missing_assignee") {
    return IsEmptyLikeString(item.owner);
  }
  if (normalizedCase == "missing_bug_reviewer") {
    return text::ToLower(Trim(item.type)) == "bug" &&
           IsEmptyLikeString(reviewer);
  }
  if (normalizedCase == "assigned_to_koa") {
    return MatchesAssignmentAlias({"koa"}, item.owner);
  }
  if (normalizedCase == "needs_review_by_koa") {
    return MatchesAssignmentAlias({"koa", "reviewer-koa"}, reviewer);
  }
  return false;
}

bool MatchesAssignmentFilters(const ItemQueryOptions& options,
                              const ItemRecord& item) {
  if (!HasAssignmentFilters(options)) {
    return true;
  }
  if (item.sourceKind != "Item") {
    return false;
  }
  if (!options.assignees.empty() &&
      !MatchesAssignmentAlias(options.assignees, item.owner)) {
    return false;
  }
  const auto reviewer = AssignmentExternalValue(item, "reviewer");
  if (!options.reviewers.empty() &&
      !MatchesAssignmentAlias(options.reviewers, reviewer)) {
    return false;
  }
  return options.assignmentCases.empty() ||
         std::any_of(options.assignmentCases.begin(),
                     options.assignmentCases.end(),
                     [&](const std::string& assignmentCase) {
                       return MatchesAssignmentCase(item, assignmentCase);
                     });
}

bool JsonHasMeaningfulContent(const Json::Value& value) {
  if (value.isNull()) {
    return false;
  }
  if (value.isString()) {
    return !IsEmptyLikeString(value.asString());
  }
  if (value.isArray()) {
    for (const auto& entry : value) {
      if (JsonHasMeaningfulContent(entry)) {
        return true;
      }
    }
    return false;
  }
  if (value.isObject()) {
    for (const auto& member : value.getMemberNames()) {
      if (JsonHasMeaningfulContent(value[member])) {
        return true;
      }
    }
    return false;
  }
  return true;
}

std::string RenderDetailFact(const std::string& label,
                             const std::string& value) {
  return "<div class=\"detail-fact\"><span class=\"detail-label\">" +
         HtmlEscape(label) +
         "</span><div class=\"detail-value\">" + HtmlEscape(value) +
         "</div></div>";
}

std::string RenderAssignmentDetailFact(const std::string& label,
                                       const std::string& value,
                                       const std::string& source,
                                       const std::string& missingValue) {
  if (IsEmptyLikeString(value)) {
    return RenderDetailFact(label, missingValue);
  }
  if (!IsInheritedProductAssignmentSource(source)) {
    return RenderDetailFact(label, value);
  }
  const auto inheritanceLabel =
      "Inherited from product default; source: " + source;
  return "<div class=\"detail-fact\"><span class=\"detail-label\">" +
         HtmlEscape(label) +
         "</span><div class=\"detail-value assignment-value\"><span class=\"assignment-alias\">" +
         HtmlEscape(value) +
         "</span><span class=\"pill assignment-source\" title=\"" +
         HtmlEscape(inheritanceLabel) + "\" aria-label=\"" +
         HtmlEscape(inheritanceLabel) +
         "\">Inherited from product default</span></div></div>";
}

std::string RenderMarkdownRegion(const std::string& markdown) {
  return "<div class=\"md-view\" data-kob-markdown=\"1\"><textarea class=\"kob-md-source\" hidden>" +
         HtmlEscape(markdown) + "</textarea></div>";
}

std::string RenderSectionPanel(const ReviewSection& section) {
  return "<section class=\"panel detail-section\"><h4>" +
         HtmlEscape(section.title) + "</h4>" +
         RenderMarkdownRegion(section.body) + "</section>";
}

std::pair<std::string, std::string> SplitReferenceProduct(
    const std::string& rawRef,
    const std::string& defaultProduct) {
  const auto cleaned = CleanListToken(rawRef);
  const auto colon = cleaned.find(':');
  if (colon == std::string::npos) {
    return {defaultProduct, cleaned};
  }
  return {Trim(cleaned.substr(0, colon)), Trim(cleaned.substr(colon + 1))};
}

std::string RenderReferenceChip(const std::string& rawRef,
                                const std::string& defaultProduct) {
  const auto cleaned = CleanListToken(rawRef);
  if (cleaned.empty()) {
    return "";
  }
  const auto [product, itemId] = SplitReferenceProduct(cleaned, defaultProduct);
  if (itemId.empty()) {
    return "";
  }
  return "<a href=\"#\" class=\"pill item-link\" data-item-id=\"" +
         HtmlEscape(itemId) + "\" data-item-product=\"" +
         HtmlEscape(product) + "\">" + HtmlEscape(cleaned) + "</a>";
}

std::string LogicalRefLabel(const Json::Value& ref) {
  for (const auto& key : {"adr_id", "item_id", "evidence_id", "topic_id",
                         "uid", "vision_id"}) {
    if (ref.isMember(key) && !ref[key].asString().empty()) {
      return ref[key].asString();
    }
  }
  return ref.get("product", "").asString();
}

std::string RenderLogicalRefChip(const Json::Value& ref,
                                 const std::string& labelPrefix = "") {
  const auto label = labelPrefix.empty()
      ? LogicalRefLabel(ref)
      : labelPrefix + ": " + LogicalRefLabel(ref);
  if (label.empty()) {
    return "";
  }
  const auto product = ref.get("product", "").asString();
  if (ref.isMember("adr_id") && !ref["adr_id"].asString().empty()) {
    return "<a href=\"#\" class=\"pill item-link\" data-item-id=\"" +
           HtmlEscape(ref["adr_id"].asString()) + "\" data-item-product=\"" +
           HtmlEscape(product) + "\">" + HtmlEscape(label) + "</a>";
  }
  if (ref.isMember("item_id") && !ref["item_id"].asString().empty()) {
    return "<a href=\"#\" class=\"pill item-link\" data-item-id=\"" +
           HtmlEscape(ref["item_id"].asString()) + "\" data-item-product=\"" +
           HtmlEscape(product) + "\">" + HtmlEscape(label) + "</a>";
  }
  return "<span class=\"pill\">" + HtmlEscape(label) + "</span>";
}

std::string RenderLogicalRefList(const Json::Value& refs,
                                 const std::string& emptyText = "No refs") {
  std::string html;
  for (const auto& ref : refs) {
    html += RenderLogicalRefChip(ref);
  }
  if (html.empty()) {
    return "<div class=\"muted\">" + HtmlEscape(emptyText) + "</div>";
  }
  return "<div class=\"detail-links\">" + html + "</div>";
}

std::string RenderDiagnosticList(const Json::Value& diagnostics) {
  std::string html;
  for (const auto& diagnostic : diagnostics) {
    html += "<div class=\"card gap-card\"><strong>" +
            HtmlEscape(diagnostic.get("code", "gap").asString()) +
            "</strong><div>" +
            HtmlEscape(diagnostic.get("message", "").asString()) +
            "</div><div class=\"muted\">" +
            HtmlEscape(diagnostic.get("target", "").asString()) +
            "</div></div>";
  }
  return html;
}

std::string RenderFocusGraphSummaryPartial(const Json::Value& item,
                                           const Json::Value& graph) {
  const auto product = item.get("product", "").asString();
  const auto itemId = item.get("id", "").asString();
  std::string openCanvasHref = "/graph?tab=graph";
  if (!product.empty()) {
    openCanvasHref += "&product=" + product;
  }
  if (!itemId.empty()) {
    openCanvasHref += "&item=" + itemId +
                      "&mode=dependency"
                      "&max_depth=2"
                      "&max_children_per_node=25"
                      "&max_total_nodes=80"
                      "&max_total_edges=120";
  }

  std::string html =
      "<section class=\"panel detail-section focus-graph-summary\" data-navigation-model=\"focus-graph-summary\"><div class=\"detail-title-row\"><h4>Focus Graph</h4>";
  if (!itemId.empty()) {
    html += "<a href=\"" + HtmlEscape(openCanvasHref) +
            "\">Open Canvas</a>";
  }
  html += "</div>";

  if (graph.isMember("error")) {
    html += "<div class=\"muted\">" +
            HtmlEscape(graph.get("error", "Unable to build focus graph.").asString()) +
            "</div></section>";
    return html;
  }

  const auto nodeCount =
      graph.get("node_count", static_cast<Json::UInt64>(graph["nodes"].size())).asUInt64();
  const auto edgeCount =
      graph.get("edge_count", static_cast<Json::UInt64>(graph["edges"].size())).asUInt64();
  const auto missingCount = graph.get(
      "missing_node_count", static_cast<Json::UInt64>(graph["missing_nodes"].size())).asUInt64();
  const auto hiddenNodeCount = graph.get("hidden_node_count", 0U).asUInt64();
  const auto hiddenEdgeCount = graph.get("hidden_edge_count", 0U).asUInt64();
  const auto maxDepth = graph.get("max_depth", 0U).asUInt64();
  const auto maxChildrenPerNode =
      graph.get("max_children_per_node", 0U).asUInt64();
  const auto maxTotalNodes =
      graph.get("max_total_nodes", graph.get("node_limit", 0U)).asUInt64();
  const auto maxTotalEdges =
      graph.get("max_total_edges", graph.get("edge_limit", 0U)).asUInt64();
  const auto arraySize = [](const Json::Value& value) {
    return value.isArray() ? static_cast<Json::UInt64>(value.size())
                           : Json::UInt64{0};
  };
  const auto currentKey = product + ":" + itemId;
  Json::UInt64 childCount = 0;
  for (const auto& edge : graph["edges"]) {
    if (edge.get("kind", "").asString() == "parent" &&
        edge.get("from", "").asString() == currentKey) {
      ++childCount;
    }
  }
  const auto blockerCount = arraySize(item["links"]["blocked_by"]);
  const auto blockedItemCount = arraySize(item["links"]["blocks"]);
  const auto relatedCount = arraySize(item["links"]["relates"]);
  const auto evidenceRefCount = arraySize(item["evidence_refs"]);

  html += "<div class=\"detail-facts\">" +
          RenderDetailFact("Nodes", std::to_string(nodeCount)) +
          RenderDetailFact("Edges", std::to_string(edgeCount)) +
          RenderDetailFact("Blockers", std::to_string(blockerCount)) +
          RenderDetailFact("Blocked items", std::to_string(blockedItemCount)) +
          RenderDetailFact("Children", std::to_string(childCount)) +
          RenderDetailFact("Related refs", std::to_string(relatedCount)) +
          RenderDetailFact("Evidence refs", std::to_string(evidenceRefCount)) +
          RenderDetailFact("Missing refs", std::to_string(missingCount)) +
          RenderDetailFact("Hidden nodes", std::to_string(hiddenNodeCount)) +
          RenderDetailFact("Hidden edges", std::to_string(hiddenEdgeCount)) +
          RenderDetailFact(
              "Caps",
              "depth " + std::to_string(maxDepth) + " / children " +
                  std::to_string(maxChildrenPerNode) + " / nodes " +
                  std::to_string(maxTotalNodes) + " / edges " +
                  std::to_string(maxTotalEdges)) +
          "</div>";

  std::vector<std::string> missingRefs;
  for (const auto& missing : graph["missing_nodes"]) {
    auto label = missing.get("ref", "").asString();
    if (label.empty()) {
      label = missing.get("id", "").asString();
    }
    if (!label.empty()) {
      missingRefs.push_back(label);
    }
    if (missingRefs.size() >= 6) {
      break;
    }
  }
  std::string missingRefsHtml;
  for (const auto& value : missingRefs) {
    const auto cleaned = CleanListToken(value);
    if (cleaned.empty()) {
      continue;
    }
    missingRefsHtml +=
        "<span class=\"pill missing\">" + HtmlEscape(cleaned) + "</span>";
  }
  if (!missingRefsHtml.empty()) {
    missingRefsHtml = "<div class=\"detail-links\">" + missingRefsHtml + "</div>";
  }
  if (!missingRefsHtml.empty()) {
    html += "<div><div class=\"detail-label\">Missing refs</div>" +
            missingRefsHtml + "</div>";
  }

  if (!graph["diagnostics"].empty()) {
    html += "<div><div class=\"detail-label\">Diagnostics</div>" +
            RenderDiagnosticList(graph["diagnostics"]) + "</div>";
  }

  html += "</section>";
  return html;
}

std::string RenderHandoffIssueList(const Json::Value& issues,
                                   const std::string& emptyText) {
  if (!issues.isArray() || issues.empty()) {
    return "<div class=\"muted\">" + HtmlEscape(emptyText) + "</div>";
  }
  std::string html;
  for (const auto& issue : issues) {
    html += "<div class=\"card gap-card\"><strong>" +
            HtmlEscape(issue.get("code", "gap").asString()) +
            "</strong><div>" +
            HtmlEscape(issue.get("message", "").asString()) +
            "</div><div class=\"muted\">" +
            HtmlEscape(issue.get("severity", "").asString()) +
            "</div></div>";
  }
  return html;
}

std::string RenderHandoffPreviewField(const std::string& label,
                                      const Json::Value& value) {
  if (value.isArray()) {
    std::string chips;
    for (const auto& entry : value) {
      const auto text = entry.asString();
      if (!text.empty()) {
        chips += "<span class=\"pill\">" + HtmlEscape(text) + "</span>";
      }
    }
    if (chips.empty()) {
      chips = "<div class=\"muted\">Missing</div>";
    } else {
      chips = "<div class=\"detail-links\">" + chips + "</div>";
    }
    return "<div><div class=\"detail-label\">" + HtmlEscape(label) +
           "</div>" + chips + "</div>";
  }
  const auto text = value.asString();
  return "<div><div class=\"detail-label\">" + HtmlEscape(label) +
         "</div><div class=\"detail-value\">" +
         (text.empty() ? "<span class=\"muted\">Missing</span>" : HtmlEscape(text)) +
         "</div></div>";
}

std::string RenderHandoffReadinessRow(const Json::Value& row) {
  const auto product = row.get("product", "").asString();
  const auto itemId = row.get("item_id", "").asString();
  const auto title = row.get("title", itemId).asString();
  const auto& preview = row["handoff_preview"];
  std::string html =
      "<div class=\"card handoff-row\" data-handoff-readiness-row=\"" +
      HtmlEscape(itemId) +
      "\" data-selectable-item=\"true\" data-item-id=\"" +
      HtmlEscape(itemId) + "\" data-item-product=\"" + HtmlEscape(product) +
      "\" tabindex=\"-1\" aria-selected=\"false\" role=\"option\">";
  html += "<div class=\"detail-title-row\"><strong><a href=\"#\" class=\"item-link\" data-item-id=\"" +
          HtmlEscape(itemId) + "\" data-item-product=\"" + HtmlEscape(product) +
          "\">" + HtmlEscape(title) + "</a></strong>" +
          RenderPill(row.get("status", "unknown").asString()) + "</div>";
  html += "<div class=\"muted\"><code>" + HtmlEscape(itemId) + "</code> / " +
          HtmlEscape(product) + " / " +
          HtmlEscape(row.get("type", "").asString()) + " / " +
          HtmlEscape(row.get("state", "").asString()) + "</div>";
  html += "<div class=\"detail-facts\">" +
          RenderDetailFact("Safe to hand off",
                           row.get("safe_to_handoff", false).asBool() ? "true" : "false") +
          RenderDetailFact("Blockers",
                           std::to_string(row.get("blocker_count", 0U).asUInt64())) +
          RenderDetailFact("Gaps",
                           std::to_string(row.get("gap_count", 0U).asUInt64())) +
          RenderDetailFact("Dispatch boundary",
                           "KOA / Ark Console") +
          "</div>";
  html += "<div class=\"handoff-preview-grid\">" +
          RenderHandoffPreviewField("Repo", preview["repo"]) +
          RenderHandoffPreviewField("Goal", preview["goal"]) +
          RenderHandoffPreviewField("Non-goals", preview["non_goals"]) +
          RenderHandoffPreviewField("Validation commands",
                                    preview["validation_commands"]) +
          RenderHandoffPreviewField("Expected result artifact",
                                    preview["expected_result_artifact"]) +
          RenderHandoffPreviewField("Reporting format",
                                    preview["reporting_format"]) +
          "</div>";
  html += "<div><div class=\"detail-label\">Blockers</div>" +
          RenderHandoffIssueList(row["blockers"], "No blockers") + "</div>";
  if (!row["gaps"].empty() || !row["diagnostics"].empty()) {
    html += "<div><div class=\"detail-label\">Gaps</div>" +
            RenderHandoffIssueList(row["gaps"], "No gaps") +
            RenderHandoffIssueList(row["diagnostics"], "No diagnostics") + "</div>";
  }
  html += "<div class=\"muted\">" +
          HtmlEscape(row.get("recommended_human_action", "").asString()) +
          "</div></div>";
  return html;
}

std::string RenderTreeNavigationSummary(const Json::Value& node) {
  const auto& navigation = node["navigation"];
  if (!NavigationHasContent(navigation)) {
    return "";
  }
  std::string html = "<span class=\"tree-nav\" aria-label=\"Product Map refs\">";
  if (!navigation["adr_refs"].empty()) {
    html += "<span class=\"muted\">ADR</span>";
    for (const auto& ref : navigation["adr_refs"]) {
      html += RenderLogicalRefChip(ref);
    }
  }
  if (!navigation["evidence_refs"].empty()) {
    html += "<span class=\"muted\">Evidence</span>";
    for (const auto& ref : navigation["evidence_refs"]) {
      html += RenderLogicalRefChip(ref);
    }
  }
  if (!navigation["diagnostics"].empty()) {
    html += "<span class=\"pill missing\">Gaps " +
            std::to_string(navigation["diagnostics"].size()) + "</span>";
  }
  html += "</span>";
  return html;
}

std::string RenderTextChip(const std::string& value) {
  const auto cleaned = CleanListToken(value);
  if (cleaned.empty()) {
    return "";
  }
  return "<span class=\"pill\">" + HtmlEscape(cleaned) + "</span>";
}

std::string RenderPillRow(const std::vector<std::string>& values,
                          const std::function<std::string(const std::string&)>& renderer) {
  std::string chips;
  for (const auto& value : values) {
    const auto chip = renderer(value);
    if (!chip.empty()) {
      chips += chip;
    }
  }
  if (chips.empty()) {
    return "";
  }
  return "<div class=\"detail-links\">" + chips + "</div>";
}

std::string RenderKeyValueRows(
    const std::vector<std::pair<std::string, std::string>>& rows) {
  std::string html;
  for (const auto& [label, value] : rows) {
    if (IsEmptyLikeString(value)) {
      continue;
    }
    html += "<div class=\"detail-kv\"><div class=\"detail-label\">" +
            HtmlEscape(label) + "</div><div class=\"detail-value\">" +
            HtmlEscape(value) + "</div></div>";
  }
  if (html.empty()) {
    return "";
  }
  return "<div class=\"detail-kv-list\">" + html + "</div>";
}

std::optional<Json::Value> FindProductMapNode(const Json::Value& navigation,
                                              const std::string& nodeId) {
  for (const auto& node : navigation["nodes"]) {
    if (node.get("id", "").asString() == nodeId) {
      return node;
    }
  }
  return std::nullopt;
}

Json::Value ProductMapRefsFromEdges(const Json::Value& navigation,
                                    const std::string& fromNodeId,
                                    const std::set<std::string>& edgeTypes) {
  Json::Value refs(Json::arrayValue);
  for (const auto& edge : navigation["edges"]) {
    if (edge.get("from", "").asString() != fromNodeId ||
        !edgeTypes.count(edge.get("edge_type", "").asString())) {
      continue;
    }
    const auto targetNode =
        FindProductMapNode(navigation, edge.get("to", "").asString());
    if (targetNode.has_value()) {
      AppendUniqueJson(refs, (*targetNode)["ref"]);
    }
  }
  return refs;
}

bool DiagnosticHasEvidenceRef(const Json::Value& diagnostic,
                              const Json::Value& ref) {
  const auto encoded = JsonCompactString(ref);
  for (const auto& candidate : diagnostic["evidence_refs"]) {
    if (JsonCompactString(candidate) == encoded) {
      return true;
    }
  }
  return false;
}

Json::Value ProductMapDiagnosticsForTarget(
    const Json::Value& navigation,
    const std::string& target,
    const Json::Value& sourceRef = Json::Value(Json::nullValue)) {
  Json::Value diagnostics(Json::arrayValue);
  for (const auto& diagnostic : navigation["diagnostics"]) {
    if (diagnostic.get("target", "").asString() == target ||
        (sourceRef.isObject() && DiagnosticHasEvidenceRef(diagnostic, sourceRef))) {
      AppendUniqueJson(diagnostics, diagnostic);
    }
  }
  return diagnostics;
}

std::string RenderProductMapItemNavigationPartial(
    const Json::Value& item,
    const Json::Value& navigation,
    const Json::Value& decisionRadar = Json::Value(Json::nullValue)) {
  const auto nodeId = ProductMapNodeIdForItem(item);
  if (nodeId.empty() || item.get("type", "").asString() == "ADR") {
    return "";
  }

  const auto adrRefs =
      ProductMapRefsFromEdges(navigation, nodeId, {"decided_by"});
  const auto evidenceRefs =
      ProductMapRefsFromEdges(navigation, nodeId, {"has_evidence", "supported_by"});
  const auto relatedRefs =
      ProductMapRefsFromEdges(navigation, nodeId, {"contains", "contextualizes"});
  const auto diagnostics = ProductMapDiagnosticsForTarget(navigation, nodeId);
  const auto decisionDebtRows = decisionRadar.isObject()
      ? DecisionRadarRowsForItem(decisionRadar, item)
      : Json::Value(Json::arrayValue);
  const auto decisionDebtRefs = DecisionRadarAdrRefsForRows(decisionDebtRows);
  if (adrRefs.empty() && evidenceRefs.empty() && relatedRefs.empty() &&
      diagnostics.empty() && decisionDebtRefs.empty()) {
    return "";
  }

  std::string html =
      "<section class=\"panel detail-section product-map-navigation\" data-navigation-model=\"product-map\"><h4>Product Map navigation</h4>";
  html += "<div class=\"detail-stack\">";
  if (!adrRefs.empty()) {
    html += "<div><div class=\"detail-label\">ADRs</div>" +
            RenderLogicalRefList(adrRefs) + "</div>";
  }
  if (!evidenceRefs.empty()) {
    html += "<div><div class=\"detail-label\">Evidence</div>" +
            RenderLogicalRefList(evidenceRefs) + "</div>";
  }
  if (!relatedRefs.empty()) {
    html += "<div><div class=\"detail-label\">Related backlog items</div>" +
            RenderLogicalRefList(relatedRefs) + "</div>";
  }
  if (!decisionDebtRefs.empty()) {
    html += "<div><div class=\"detail-label\">Decision debt</div>" +
            RenderLogicalRefList(decisionDebtRefs) +
            "<div class=\"muted\">Advisory radar links for affected ADRs.</div></div>";
  }
  if (!diagnostics.empty()) {
    html += "<div><div class=\"detail-label\">Gaps</div>" +
            RenderDiagnosticList(diagnostics) + "</div>";
  }
  html += "</div></section>";
  return html;
}

std::string RenderFeatureEvolutionTimelinePartial(const Json::Value& timeline) {
  if (!timeline.isObject()) {
    return "";
  }
  std::string html =
      "<section class=\"panel detail-section feature-evolution-timeline\" data-navigation-model=\"feature-evolution-timeline\"><h4>Feature Evolution</h4>";
  if (timeline["events"].empty()) {
    html += "<div class=\"muted\">" +
            HtmlEscape(timeline.get("empty_state", "No Feature Evolution events.").asString()) +
            "</div>";
  } else {
    for (const auto& event : timeline["events"]) {
      html += "<div class=\"card feature-evolution-event\" data-feature-evolution-event=\"" +
              HtmlEscape(event.get("event_id", "").asString()) +
              "\" data-event-type=\"" +
              HtmlEscape(event.get("event_type", "").asString()) + "\">";
      html += "<div><strong>" +
              HtmlEscape(std::to_string(event.get("ordering", 0U).asUInt())) +
              ". <code>" + HtmlEscape(event.get("event_id", "").asString()) +
              "</code></strong> " +
              RenderPill(event.get("event_type", "unknown").asString()) + "</div>";
      if (!event.get("occurred_at", "").asString().empty()) {
        html += "<div class=\"muted\">" +
                HtmlEscape(event.get("occurred_at", "").asString()) + "</div>";
      }
      html += "<div>" + HtmlEscape(event.get("summary", "").asString()) +
              "</div>";
      html += "<div class=\"detail-stack\">";
      Json::Value affectedRefs(Json::arrayValue);
      if (event["affected_feature_ref"].isObject() &&
          !FeatureEvolutionRefId(event["affected_feature_ref"]).empty()) {
        AppendUniqueJson(affectedRefs, event["affected_feature_ref"]);
      }
      html += "<div><div class=\"detail-label\">Affected feature</div>" +
              RenderLogicalRefList(affectedRefs, "No affected feature ref") +
              "</div>";
      html += "<div><div class=\"detail-label\">Event ref</div><div class=\"detail-links\"><span class=\"pill\"><code>" +
              HtmlEscape(event.get("event_id", "").asString()) +
              "</code></span></div></div>";
      if (!event["source_refs"].empty()) {
        html += "<div><div class=\"detail-label\">Source refs</div>" +
                RenderLogicalRefList(event["source_refs"]) + "</div>";
      }
      if (!event["evidence_refs"].empty()) {
        html += "<div><div class=\"detail-label\">Evidence refs</div>" +
                RenderLogicalRefList(event["evidence_refs"]) + "</div>";
      }
      if (!event["relationships"].empty()) {
        html += "<div><div class=\"detail-label\">Design-history relationships</div><div class=\"detail-links\">";
        for (const auto& relationship : event["relationships"]) {
          const auto edgeType = relationship.get("edge_type", "").asString();
          html += "<span class=\"pill\" data-feature-evolution-relation=\"" +
                  HtmlEscape(edgeType) + "\">" + HtmlEscape(edgeType) +
                  ": <code>" +
                  HtmlEscape(relationship.get("from", "").asString()) +
                  "</code> -&gt; <code>" +
                  HtmlEscape(relationship.get("to", "").asString()) +
                  "</code></span>";
        }
        html += "</div></div>";
      }
      if (!event["diagnostics"].empty()) {
        html += "<div><div class=\"detail-label\">Event gaps</div>" +
                RenderDiagnosticList(event["diagnostics"]) + "</div>";
      }
      html += "</div></div>";
    }
  }
  if (!timeline["diagnostics"].empty()) {
    html += "<div><div class=\"detail-label\">Feature Evolution gaps</div>" +
            RenderDiagnosticList(timeline["diagnostics"]) + "</div>";
  }
  html += "</section>";
  return html;
}

std::string RenderAdrLifecyclePartial(const Json::Value& item,
                                      const Json::Value& navigation) {
  if (item.get("type", "").asString() != "ADR") {
    return "";
  }

  const auto product = item.get("product", "").asString();
  const auto adrId = item.get("id", "").asString();
  const auto adrNodeId = ProductMapNodeId("adr", adrId);
  const auto adrRef = MakeLogicalRef(product, "", adrId);
  Json::Value featureRefs(Json::arrayValue);
  Json::Value evidenceRefs(Json::arrayValue);
  Json::Value supersededRefs(Json::arrayValue);

  for (const auto& rawRef : item["feature_refs"]) {
    const auto [refProduct, refId] =
        SplitReferenceProduct(rawRef.asString(), product);
    if (!refId.empty()) {
      AppendUniqueJson(featureRefs, MakeLogicalRef(refProduct, refId));
    }
  }
  for (const auto& rawRef : item["evidence_refs"]) {
    const auto [refProduct, refId] =
        SplitReferenceProduct(rawRef.asString(), product);
    if (!refId.empty()) {
      AppendUniqueJson(evidenceRefs, MakeLogicalRef(refProduct, refId, "", refId));
    }
  }
  for (const auto& rawRef : item["superseded_by"]) {
    const auto [refProduct, refId] =
        SplitReferenceProduct(rawRef.asString(), product);
    if (!refId.empty()) {
      AppendUniqueJson(supersededRefs, MakeLogicalRef(refProduct, "", refId));
    }
  }

  const auto diagnostics =
      ProductMapDiagnosticsForTarget(navigation, adrNodeId, adrRef);
  std::string html =
      "<section class=\"panel detail-section adr-navigation\" data-navigation-model=\"adr-lifecycle\"><h4>ADR decision navigation</h4>";
  html += "<div class=\"detail-facts\">" +
          RenderDetailFact("Decision status",
                           item.get("decision_status", "").asString().empty()
                               ? "metadata gap"
                               : item.get("decision_status", "").asString()) +
          RenderDetailFact("Revisit condition",
                           item.get("revisit_condition", "").asString().empty()
                               ? "none recorded"
                               : item.get("revisit_condition", "").asString()) +
          "</div>";
  html += "<div class=\"detail-stack\">";
  html += "<div><div class=\"detail-label\">Impacted features / follow-up work</div>" +
          RenderLogicalRefList(featureRefs, "No impacted feature refs recorded") +
          "</div>";
  if (!item.get("accepted_option", "").asString().empty()) {
    html += "<div><div class=\"detail-label\">Accepted option</div><div class=\"detail-value\">" +
            HtmlEscape(item.get("accepted_option", "").asString()) +
            "</div></div>";
  }
  if (!item["rejected_options"].empty()) {
    html += "<div><div class=\"detail-label\">Rejected options</div>" +
            RenderPillRow(
                [&]() {
                  std::vector<std::string> values;
                  for (const auto& rejected : item["rejected_options"]) {
                    values.push_back(rejected.asString());
                  }
                  return values;
                }(),
                [](const std::string& value) { return RenderTextChip(value); }) +
            "</div>";
  }
  html += "<div><div class=\"detail-label\">Superseded by</div>" +
          RenderLogicalRefList(supersededRefs, "No supersession refs recorded") +
          "</div>";
  html += "<div><div class=\"detail-label\">Linked evidence</div>" +
          RenderLogicalRefList(evidenceRefs, "No evidence refs recorded") +
          "</div>";
  if (!diagnostics.empty()) {
    html += "<div><div class=\"detail-label\">Gaps</div>" +
            RenderDiagnosticList(diagnostics) + "</div>";
  }
  html += "</div></section>";
  return html;
}

std::string RenderDecisionRadarRow(const Json::Value& row) {
  std::string categoryPills;
  for (const auto& category : row["categories"]) {
    categoryPills += RenderPill(category.asString());
  }
  std::string html =
      "<div class=\"card decision-radar-row\" data-decision-radar-row=\"" +
      HtmlEscape(row.get("adr_id", "").asString()) + "\">";
  html += "<div class=\"detail-title-row\"><strong>" +
          HtmlEscape(row.get("title", row.get("adr_id", "ADR")).asString()) +
          "</strong>" + categoryPills + "</div>";
  html += "<div class=\"muted\"><code>" +
          HtmlEscape(row.get("adr_id", "").asString()) + "</code> / " +
          HtmlEscape(row.get("product", "").asString()) + "</div>";
  html += "<div class=\"detail-facts\">" +
          RenderDetailFact("Decision status",
                           row.get("decision_status", "metadata_gap").asString()) +
          RenderDetailFact("Radar status",
                           row.get("radar_status", "unknown").asString()) +
          RenderDetailFact("Advisory",
                           row.get("advisory_only", true).asBool() ? "true" : "false") +
          "</div>";
  html += "<div class=\"detail-stack\">";
  html += "<div><div class=\"detail-label\">Affected feature or Product Map node</div>" +
          RenderLogicalRefList(row["affected_refs"],
                               "No impacted feature refs recorded") +
          "</div>";
  html += "<div><div class=\"detail-label\">Revisit condition</div><div class=\"detail-value\">" +
          HtmlEscape(row.get("revisit_condition", "none recorded").asString()) +
          "</div></div>";
  html += "<div><div class=\"detail-label\">Current signal / evidence</div><div class=\"detail-value\">" +
          HtmlEscape(row.get("current_signal", "").asString()) +
          "</div>" + RenderLogicalRefList(row["evidence_refs"],
                                           "No evidence refs recorded") +
          "</div>";
  html += "<div><div class=\"detail-label\">Recommended human review action</div><div class=\"detail-value\">" +
          HtmlEscape(row.get("recommended_human_review_action", "").asString()) +
          "</div></div>";
  if (!row["superseded_by"].empty()) {
    html += "<div><div class=\"detail-label\">Superseded by</div>" +
            RenderLogicalRefList(row["superseded_by"]) + "</div>";
  }
  if (!row["diagnostics"].empty()) {
    html += "<div><div class=\"detail-label\">Gaps</div>" +
            RenderDiagnosticList(row["diagnostics"]) + "</div>";
  }
  html += "</div></div>";
  return html;
}

std::string RenderVersionGoalCard(const Json::Value& goal) {
  std::string html =
      "<div class=\"card roadmap-goal\" data-roadmap-goal=\"" +
      HtmlEscape(goal.get("goal_id", "").asString()) + "\">";
  html += "<div class=\"detail-title-row\"><strong>" +
          HtmlEscape(goal.get("summary", goal.get("goal_id", "Goal")).asString()) +
          "</strong>" + RenderPill(goal.get("status", "Unknown").asString()) +
          "</div>";
  html += "<div class=\"muted\"><code>" +
          HtmlEscape(goal.get("goal_id", "").asString()) + "</code> / " +
          HtmlEscape(goal.get("product", "").asString()) + " / target " +
          HtmlEscape(goal.get("target_version", "unknown").asString()) +
          "</div>";
  html += "<div class=\"detail-facts\">" +
          RenderDetailFact("Declared", goal.get("declared_status", "Unknown").asString()) +
          RenderDetailFact("Evidence quality", goal.get("evidence_quality", "unclear").asString()) +
          RenderDetailFact("Closed tickets", std::to_string(goal.get("closed_ticket_count", 0U).asUInt64())) +
          RenderDetailFact("Evidence-backed", std::to_string(goal.get("evidence_backed_count", 0U).asUInt64())) +
          RenderDetailFact("Implemented/unverified", std::to_string(goal.get("implemented_unverified_count", 0U).asUInt64())) +
          "</div>";
  if (!goal.get("gap_state", "").asString().empty()) {
    html += "<div><div class=\"detail-label\">Gap state</div><div class=\"detail-value\">" +
            HtmlEscape(goal.get("gap_state", "").asString()) + "</div></div>";
  }
  if (!goal.get("rationale", "").asString().empty()) {
    html += "<div><div class=\"detail-label\">Decision rationale</div><div class=\"detail-value\">" +
            HtmlEscape(goal.get("rationale", "").asString()) + "</div></div>";
  }
  html += "<div><div class=\"detail-label\">Linked refs</div>" +
          RenderLogicalRefList(goal["linked_refs"],
                               "No linked refs; roadmap status is unsupported") +
          "</div>";
  if (!goal["diagnostics"].empty()) {
    html += "<div><div class=\"detail-label\">Gaps</div>" +
            RenderDiagnosticList(goal["diagnostics"]) + "</div>";
  }
  html += "<div class=\"muted\">" +
          HtmlEscape(goal.get("status_reason", "").asString()) + "</div>";
  html += "</div>";
  return html;
}

std::string RenderGateStatusCard(const Json::Value& gate) {
  std::string html = "<div class=\"review-lane detail-gate\"><div class=\"detail-title-row\"><strong>" +
                     HtmlEscape(gate.get("label", gate.get("name", "Gate")).asString()) +
                     " gate</strong> " + RenderPill(gate.get("state", "unknown").asString()) +
                     "</div>";
  if (JsonHasMeaningfulContent(gate["blockers"])) {
    html += "<div class=\"detail-stack\"><div class=\"detail-label\">Blockers</div><ul>";
    for (const auto& blocker : gate["blockers"]) {
      if (!IsEmptyLikeString(blocker.asString())) {
        html += "<li>" + HtmlEscape(blocker.asString()) + "</li>";
      }
    }
    html += "</ul></div>";
  } else {
    html += "<div class=\"muted\">No blockers.</div>";
  }

  html += "<div class=\"detail-stack\"><div class=\"detail-label\">Native checks</div>";
  if (!JsonHasMeaningfulContent(gate["native_checks"])) {
    html += "<div class=\"muted\">No native checks.</div>";
  } else {
    for (const auto& check : gate["native_checks"]) {
      html += "<div class=\"evidence-row\"><strong>" +
              HtmlEscape(check.get("name", "check").asString()) + "</strong>" +
              RenderPill(check.get("status", "unknown").asString()) +
              "<span class=\"muted\">" +
              HtmlEscape(check.get("evidence", "").asString()) +
              "</span></div>";
    }
  }

  if (JsonHasMeaningfulContent(gate["source_fields"])) {
    std::vector<std::string> fields;
    for (const auto& field : gate["source_fields"]) {
      if (!IsEmptyLikeString(field.asString())) {
        fields.push_back(field.asString());
      }
    }
    const auto fieldRow = RenderPillRow(fields, [](const std::string& value) {
      return RenderTextChip(value);
    });
    if (!fieldRow.empty()) {
      html += "<div class=\"detail-stack\"><div class=\"detail-label\">Source fields</div>" +
              fieldRow + "</div>";
    }
  }

  html += "</div>";
  return html;
}

std::map<std::string, bool> ExtractSectionContentPresence(
    const std::string& content,
    const std::vector<std::string>& sectionNames) {
  std::set<std::string> required;
  for (const auto& sectionName : sectionNames) {
    required.insert(NormalizeSectionName(sectionName));
  }

  std::map<std::string, bool> present;
  for (const auto& sectionName : required) {
    present[sectionName] = false;
  }

  std::string activeSection;
  bool activeHasContent = false;
  auto closeActiveSection = [&]() {
    if (!activeSection.empty()) {
      present[activeSection] = activeHasContent;
      activeSection.clear();
      activeHasContent = false;
    }
  };

  for (const auto& line : SplitLines(content)) {
    const auto trimmed = Trim(line);
    if (StartsWith(trimmed, "#")) {
      closeActiveSection();
      const auto titleStart = trimmed.find_first_not_of('#');
      if (titleStart == std::string::npos) {
        continue;
      }
      const auto sectionName = NormalizeSectionName(trimmed.substr(titleStart));
      if (required.count(sectionName) > 0) {
        activeSection = sectionName;
      }
      continue;
    }
    if (!activeSection.empty() && !trimmed.empty()) {
      activeHasContent = true;
    }
  }
  closeActiveSection();
  return present;
}

Json::Value MakeGateStatus(const std::string& name,
                           const std::string& label,
                           const std::string& state,
                           const std::vector<std::string>& blockers,
                           const Json::Value& nativeChecks,
                           const std::vector<std::string>& sourceFields) {
  Json::Value gate(Json::objectValue);
  gate["name"] = name;
  gate["label"] = label;
  gate["state"] = state;
  gate["blockers"] = MakeArray(blockers);
  gate["native_checks"] = nativeChecks;
  gate["source_fields"] = MakeArray(sourceFields);
  return gate;
}

Json::Value BuildReadyGateStatus(const ItemRecord& item) {
  Json::Value checks(Json::arrayValue);
  const bool structuralRoot = item.type == "Initiative" || item.type == "Epic";
  const std::vector<std::string> requiredSections = structuralRoot
      ? std::vector<std::string>{"Context", "Goal"}
      : std::vector<std::string>{"Context", "Goal", "Acceptance Criteria", "Risks / Dependencies"};
  std::vector<std::string> sourceFields = {"source_kind", "state"};
  for (const auto& sectionName : requiredSections) {
    sourceFields.push_back("content.sections." + sectionName);
  }
  if (item.sourceKind != "Item") {
    checks.append(MakeValidationCheck("applicable_source_kind", "unknown",
                                      "Ready gate applies only to backlog item Markdown."));
    return MakeGateStatus("ready", "Ready", "unknown", {}, checks,
                          {"source_kind"});
  }

  const auto state = text::ToLower(item.state);
  if (state != "ready") {
    checks.append(MakeValidationCheck("ready_state", "unknown",
                                      "Item state is not Ready."));
    return MakeGateStatus("ready", "Ready", "unknown", {}, checks,
                          {"state"});
  }

  const auto sectionPresence =
      ExtractSectionContentPresence(item.rawContent, requiredSections);
  std::vector<std::string> missing;
  for (const auto& sectionName : requiredSections) {
    const auto normalized = NormalizeSectionName(sectionName);
    const auto found = sectionPresence.find(normalized);
    if (found == sectionPresence.end() || !found->second) {
      missing.push_back("missing section: " + sectionName);
    }
  }

  const std::string requirementMessage = structuralRoot
      ? "Context and Goal sections must contain content."
      : "Context, Goal, Acceptance Criteria, and Risks / Dependencies sections must contain content.";
  checks.append(MakeValidationCheck(
      "required_ready_sections", missing.empty() ? "passed" : "failed",
      requirementMessage));
  return MakeGateStatus("ready", "Ready", missing.empty() ? "passed" : "failed",
                        missing, checks, sourceFields);
}

std::vector<std::string> EvidenceMissingBlockers(const Json::Value& evidence) {
  std::vector<std::string> blockers;
  for (const auto& missing : evidence["missing"]) {
    blockers.push_back("missing evidence: " + missing.asString());
  }
  if (blockers.empty()) {
    blockers.push_back("missing sufficient evidence");
  }
  return blockers;
}

Json::Value BuildReviewGateStatus(const ItemRecord& item,
                                  const Json::Value& evidence) {
  Json::Value checks(Json::arrayValue);
  if (item.sourceKind != "Item") {
    checks.append(MakeValidationCheck("applicable_source_kind", "unknown",
                                      "Review gate applies only to backlog item Markdown."));
    return MakeGateStatus("review", "Review", "unknown", {}, checks,
                          {"source_kind"});
  }

  const auto state = text::ToLower(item.state);
  const bool evidenceComplete = evidence["complete"].asBool();
  if (state == "review") {
    checks.append(MakeValidationCheck("review_state", "passed",
                                      "Item is in Review."));
    checks.append(MakeValidationCheck("review_evidence", evidenceComplete ? "passed" : "failed",
                                      "Review path requires sufficient evidence."));
    return MakeGateStatus("review", "Review", evidenceComplete ? "passed" : "failed",
                          evidenceComplete ? std::vector<std::string>{}
                                           : EvidenceMissingBlockers(evidence),
                          checks, {"state", "evidence.complete", "evidence.missing"});
  }

  if (state == "done" && !evidenceComplete) {
    checks.append(MakeValidationCheck("review_done_path_evidence", "failed",
                                      "Done path lacks sufficient review evidence."));
    return MakeGateStatus("review", "Review", "failed",
                          EvidenceMissingBlockers(evidence), checks,
                          {"state", "evidence.complete", "evidence.missing"});
  }

  checks.append(MakeValidationCheck("review_applicability", "unknown",
                                    "Item is not in Review and has no failed Done review evidence path."));
  return MakeGateStatus("review", "Review", "unknown", {}, checks,
                        {"state", "evidence.complete"});
}

Json::Value BuildDoneGateStatus(const ItemRecord& item,
                                const Json::Value& evidence) {
  Json::Value checks(Json::arrayValue);
  if (item.sourceKind != "Item") {
    checks.append(MakeValidationCheck("applicable_source_kind", "unknown",
                                      "Done gate applies only to backlog item Markdown."));
    return MakeGateStatus("done", "Done", "unknown", {}, checks,
                          {"source_kind"});
  }

  const auto state = text::ToLower(item.state);
  if (state != "done") {
    checks.append(MakeValidationCheck("done_state", "unknown",
                                      "Item state is not Done."));
    return MakeGateStatus("done", "Done", "unknown", {}, checks,
                          {"state"});
  }

  const bool evidenceComplete = evidence["complete"].asBool();
  checks.append(MakeValidationCheck("done_state", "passed", "Item is in Done."));
  checks.append(MakeValidationCheck("done_evidence", evidenceComplete ? "passed" : "failed",
                                    "Done requires sufficient durable evidence."));
  return MakeGateStatus("done", "Done", evidenceComplete ? "passed" : "failed",
                        evidenceComplete ? std::vector<std::string>{}
                                         : EvidenceMissingBlockers(evidence),
                        checks, {"state", "evidence.complete", "evidence.missing"});
}

Json::Value BuildGateStatus(const ItemRecord& item) {
  const auto evidence = BuildEvidenceSummary(MakeEvidenceItem(item));
  Json::Value status(Json::objectValue);
  status["ready"] = BuildReadyGateStatus(item);
  status["review"] = BuildReviewGateStatus(item, evidence);
  status["done"] = BuildDoneGateStatus(item, evidence);
  return status;
}

Json::Value MakeReviewBundle(const Json::Value& item, const Json::Value& evidence) {
  Json::Value bundle(Json::objectValue);
  bundle["item"] = item;
  bundle["decision"] = "review";
  bundle["evidence"] = evidence;
  bundle["missing_evidence"] = evidence["missing"];
  bundle["recommended_action"] =
      evidence["complete"].asBool() ? "review_result" : "request_evidence";
  return bundle;
}

Json::Value ReviewSourceFields(std::initializer_list<const char*> fields) {
  Json::Value value(Json::arrayValue);
  for (const auto* field : fields) {
    value.append(field);
  }
  return value;
}

Json::Value ReviewLaneDefinition(const std::string& id,
                                 const std::string& title,
                                 const std::string& purpose,
                                 const std::string& inclusion,
                                 const std::string& exclusion,
                                 const std::string& emptyState,
                                 int priority) {
  Json::Value lane(Json::objectValue);
  lane["id"] = id;
  lane["title"] = title;
  lane["purpose"] = purpose;
  lane["inclusion_criteria"] = inclusion;
  lane["exclusion_criteria"] = exclusion;
  lane["empty_state"] = emptyState;
  lane["priority"] = priority;
  lane["read_only"] = true;
  return lane;
}

Json::Value ReviewAction(const std::string& id,
                         const std::string& label,
                         const std::string& humanDecision,
                         const std::string& targetState,
                         bool requiresConfirmation,
                         bool requiresRationale = false) {
  Json::Value action(Json::objectValue);
  action["id"] = id;
  action["label"] = label;
  action["human_decision"] = humanDecision;
  action["target_state"] = targetState;
  action["requires_confirmation"] = requiresConfirmation;
  action["requires_rationale"] = requiresRationale;
  action["starts_agent"] = false;
  action["dispatches_work"] = false;
  if (requiresConfirmation) {
    action["confirmation_label"] = "Explicit human confirmation required";
  }
  return action;
}

Json::Value ReviewActionsForLane(const std::string& lane) {
  Json::Value actions(Json::arrayValue);
  if (lane == "Ready Frontier") {
    actions.append(ReviewAction("approve_ready_boundary", "Approve Ready Boundary",
                                "approve_ready_boundary", "", false));
    actions.append(ReviewAction("defer_ready_item", "Defer Ready Item",
                                "defer_ready_item", "", false));
  } else if (lane == "Done Candidate") {
    actions.append(ReviewAction("mark_done", "Mark Done",
                                "mark_done", "Done", true));
    actions.append(ReviewAction("move_to_review", "Move to Review",
                                "move_to_review", "Review", false));
    actions.append(ReviewAction("reject_completion", "Reject Completion",
                                "reject_completion", "Review", false));
  } else if (lane == "Needs Review") {
    actions.append(ReviewAction("reopen_work", "Reopen Work",
                                "reopen_work", "InProgress", true, true));
    actions.append(ReviewAction("request_evidence", "Request Evidence",
                                "request_evidence", "", false));
    actions.append(ReviewAction("approve_for_review", "Approve For Review",
                                "approve_for_review", "", false));
    actions.append(ReviewAction("defer_review", "Defer",
                                "defer_review", "", false));
  } else if (lane == "False Done Suspect") {
    actions.append(ReviewAction("reopen_from_done", "Reopen from Done",
                                "reopen_from_done", "Review", true));
    actions.append(ReviewAction("dismiss", "Dismiss",
                                "dismiss", "", false));
    actions.append(ReviewAction("request_evidence", "Request Evidence",
                                "request_evidence", "", false));
  } else if (lane == "Evidence Gap") {
    actions.append(ReviewAction("request_evidence", "Request Evidence",
                                "request_evidence", "", false));
    actions.append(ReviewAction("accept_limitation", "Accept Limitation",
                                "accept_limitation", "", false));
    actions.append(ReviewAction("defer_evidence_gap", "Defer",
                                "defer_evidence_gap", "", false));
  } else if (lane == "Blocked/Dirty") {
    actions.append(ReviewAction("mark_blocked", "Mark Blocked",
                                "mark_blocked", "Blocked", false));
    actions.append(ReviewAction("request_cleanup", "Request Cleanup",
                                "request_cleanup", "", false));
    actions.append(ReviewAction("accept_risk", "Accept Risk",
                                "accept_risk", "", true));
  } else if (lane == "Stale/Drift") {
    actions.append(ReviewAction("revalidate_intent", "Revalidate Intent",
                                "revalidate_intent", "", false));
    actions.append(ReviewAction("drop", "Drop",
                                "drop", "Dropped", true));
    actions.append(ReviewAction("defer_stale_drift", "Defer",
                                "defer_stale_drift", "", false));
  }
  return actions;
}

struct CapabilityRouteRule {
  std::string id;
  std::string capabilityProduct;
  std::string skill;
  std::string command;
  std::string reasonCode;
  std::string reason;
  std::vector<std::string> types;
  std::vector<std::string> keywords;
};

const std::vector<CapabilityRouteRule>& CapabilityRouteRules() {
  static const std::vector<CapabilityRouteRule> rules = {
      {"native-cpp", "kano-native-cpp", "kano-cpp-expert-skill",
       "pixi run build && pixi run quick-test",
       "native_cpp_signal",
       "Native C++ or Drogon work should route to the Kano C++ skill path.",
       {"Feature", "UserStory", "Task", "SubTask", "Bug", "Issue"},
       {"c++", "cpp", "native", "cmake", "drogon", "msvc", "webview", "pixi"}},
      {"docs", "kano-docs", "kano-agent-backlog-skill",
       "review docs and update markdown references",
       "documentation_signal",
       "Documentation-heavy work should route to the Kano backlog/docs authoring path.",
       {"Feature", "UserStory", "Task", "SubTask", "Bug", "Issue"},
       {"doc", "docs", "documentation", "readme", "reference", "design note"}},
      {"git", "kano-git", "kano-git-master-skill",
       "GIT_MASTER=1 git status",
       "git_workflow_signal",
       "Git workflow work should route through the Git master path.",
       {"Feature", "UserStory", "Task", "SubTask", "Bug", "Issue"},
       {"git", "commit", "push", "branch", "worktree", "merge"}},
  };
  return rules;
}

bool RouteTypeMatches(const CapabilityRouteRule& rule, const std::string& type) {
  return rule.types.empty() ||
         std::find(rule.types.begin(), rule.types.end(), type) != rule.types.end();
}

std::string RouteDeclarationSourceField(const Json::Value& item,
                                        const std::string& token) {
  if (!item["external"].isObject()) {
    return "external.capability_route";
  }
  for (const auto& key : {"capability_route", "capability_routes", "agent_skill",
                          "skill", "route"}) {
    if (!item["external"].isMember(key)) {
      continue;
    }
    for (const auto& declared : SplitCsv(item["external"][key].asString())) {
      if (text::ToLower(Trim(declared)) == text::ToLower(Trim(token))) {
        return std::string("external.") + key;
      }
    }
  }
  return "external.capability_route";
}

std::string CapabilitySearchText(const Json::Value& item) {
  std::vector<std::string> parts = {
      item.get("id", "").asString(), item.get("type", "").asString(),
      item.get("title", "").asString(), item.get("state", "").asString(),
      item.get("area", "").asString(), item.get("topic", "").asString(),
      item.get("content", "").asString()};
  for (const auto& tag : item["tags"]) {
    parts.push_back(tag.asString());
  }
  if (item["external"].isObject()) {
    for (const auto& key : item["external"].getMemberNames()) {
      parts.push_back(key);
      parts.push_back(item["external"][key].asString());
    }
  }
  return JoinStrings(parts, "\n");
}

std::vector<std::string> CapabilityRouteDeclarations(const Json::Value& item) {
  std::vector<std::string> declarations;
  if (!item["external"].isObject()) {
    return declarations;
  }
  for (const auto& key : {"capability_route", "capability_routes", "agent_skill",
                          "skill", "route"}) {
    if (!item["external"].isMember(key)) {
      continue;
    }
    for (const auto& token : SplitCsv(item["external"][key].asString())) {
      AppendUnique(declarations, token);
    }
  }
  return declarations;
}

std::optional<CapabilityRouteRule> CapabilityRuleForToken(const std::string& token) {
  const auto normalized = text::ToLower(Trim(token));
  if (normalized.empty()) {
    return std::nullopt;
  }
  for (const auto& rule : CapabilityRouteRules()) {
    if (text::ToLower(rule.id) == normalized ||
        text::ToLower(rule.skill) == normalized ||
        text::ToLower(rule.capabilityProduct) == normalized) {
      return rule;
    }
  }
  return std::nullopt;
}

bool IsCommonRoutableType(const std::string& type) {
  static const std::vector<std::string> types = {
      "Initiative", "Epic", "Feature", "UserStory", "Task", "SubTask", "Bug", "Issue"};
  return std::find(types.begin(), types.end(), type) != types.end();
}

Json::Value CapabilityRouteToJson(const CapabilityRouteRule& rule,
                                  const Json::Value& item,
                                  const std::string& confidence,
                                  const std::string& reason,
                                  const std::vector<std::string>& sourceFields) {
  Json::Value route(Json::objectValue);
  route["id"] = rule.id;
  route["product"] = item.get("product", "").asString();
  route["item_id"] = item.get("id", "").asString();
  route["capability_product"] = rule.capabilityProduct;
  route["skill"] = rule.skill;
  route["command"] = rule.command;
  route["confidence"] = confidence;
  route["reason"] = reason.empty() ? rule.reason : reason;
  route["reason_code"] = rule.reasonCode;
  route["source_fields"] = MakeArray(sourceFields);
  route["read_only"] = true;
  route["mutation_allowed"] = false;
  route["starts_agent"] = false;
  route["dispatches_work"] = false;
  return route;
}

Json::Value FallbackCapabilityRoute(const Json::Value& item) {
  CapabilityRouteRule fallback{
      "kob-workitem", "kano-agent-backlog-skill", "kano-agent-backlog-skill",
      "scripts/kob item read --product " + item.get("product", "").asString() +
          " --item " + item.get("id", "").asString(),
      "common_item_type_fallback",
      "No explicit capability metadata matched; use the native KOB work-item review path.",
      {}, {}};
  return CapabilityRouteToJson(
      fallback, item, "medium", fallback.reason,
      {"type", "product", "item_id", "external.capability_route"});
}

Json::Value CapabilityWarning(const std::string& code,
                              const std::string& message,
                              const std::vector<std::string>& sourceFields) {
  Json::Value warning(Json::objectValue);
  warning["code"] = code;
  warning["message"] = message;
  warning["source_fields"] = MakeArray(sourceFields);
  return warning;
}

std::optional<Json::Value> FindReviewAction(const std::string& lane,
                                            const std::string& humanDecision) {
  for (const auto& action : ReviewActionsForLane(lane)) {
    if (action.get("human_decision", "").asString() == humanDecision) {
      return action;
    }
  }
  return std::nullopt;
}

const std::vector<std::string>& ReviewLaneOrder() {
  static const std::vector<std::string> order = {
      "Needs Review", "Done Candidate", "False Done Suspect",
      "Evidence Gap", "Blocked/Dirty", "Stale/Drift", "Ready Frontier"};
  return order;
}

Json::Value ReviewLaneTaxonomy() {
  Json::Value lanes(Json::arrayValue);
  lanes.append(ReviewLaneDefinition(
      "needs-review", "Needs Review",
      "Items that require a human result or evidence decision.",
      "state=Review, rejected/needs-fix marker, or explicit review reason.",
      "Items already closed with sufficient evidence unless a false-done signal exists.",
      "No items currently need human review.", 10));
  lanes.append(ReviewLaneDefinition(
      "done-candidate", "Done Candidate",
      "In-progress items with validation evidence that may be ready for review.",
      "state=InProgress and validation evidence signal is present.",
      "Items without validation evidence or already in Review/Done.",
      "No in-progress items look ready for completion review.", 20));
  lanes.append(ReviewLaneDefinition(
      "false-done-suspect", "False Done Suspect",
      "Done items whose evidence chain is incomplete.",
      "state=Done and evidence summary is incomplete.",
      "Done items with enough durable evidence signals.",
      "No Done items look under-evidenced.", 30));
  lanes.append(ReviewLaneDefinition(
      "evidence-gap", "Evidence Gap",
      "Reviewable items missing durable validation, artifact, or worklog evidence.",
      "state in Ready/Review/Done and evidence summary is incomplete.",
      "Items outside reviewable states unless another lane explains them.",
      "No reviewable items have obvious evidence gaps.", 40));
  lanes.append(ReviewLaneDefinition(
      "blocked-dirty", "Blocked/Dirty",
      "Items blocked by humans or by dirty/uncommitted work signals.",
      "state=Blocked or item text mentions dirty/uncommitted work.",
      "Ordinary Ready/Review items without blocker or dirty-work evidence.",
      "No blocker or dirty-work items are visible.", 50));
  lanes.append(ReviewLaneDefinition(
      "stale-drift", "Stale/Drift",
      "Items whose text signals stale intent, drift, timeout, or freshness risk.",
      "Item id, title, or body mentions stale, drift, outdated, timeout, or timed out.",
      "Fresh items with no drift/freshness terms.",
      "No stale or drift candidates are visible.", 60));
  lanes.append(ReviewLaneDefinition(
      "ready-frontier", "Ready Frontier",
      "Ready items waiting for human approval, dispatch, or prioritization.",
      "state=Ready.",
      "Items already in execution, review, blocked, done, or dropped.",
      "No Ready items are waiting at the frontier.", 70));
  return lanes;
}

Json::Value MakeReviewQueueBundle(
    const Json::Value& bundle,
    const std::string& queue,
    const std::string& reasonCode,
    const std::string& reason,
    const Json::Value& sourceFields,
    const std::string& suggestedDecision,
    const std::string& diagnosticStatus = "deterministic",
    const std::string& confidence = "high") {
  Json::Value out = bundle;
  out["review_queue"] = queue;
  out["reason_code"] = reasonCode;
  out["review_reason"] = reason;
  out["reason_text"] = reason;
  out["source_fields"] = sourceFields;
  out["confidence"] = confidence;
  out["diagnostic_status"] = diagnosticStatus;
  out["suggested_decision"] = suggestedDecision;
  out["suggested_human_decision"] = suggestedDecision;
  out["actions"] = ReviewActionsForLane(queue);
  return out;
}

std::string WorklogRef(const Json::Value& item) {
  return item.get("id", "").asString() + "#worklog";
}

std::string DatePrefix(const std::string& value) {
  if (value.size() >= 10 && value[4] == '-' && value[7] == '-') {
    return value.substr(0, 10);
  }
  return "";
}

bool JsonBoolAt(const Json::Value& value, const std::string& key) {
  return value.isObject() && value.isMember(key) && value[key].asBool();
}

bool HasPushEvidence(const std::string& content) {
  return ContentContainsAny(content, {"push", "pushed", "remote_publication", "remote publication", "origin/", "published branch"});
}

std::optional<std::string> EvidenceField(const std::string& content,
                                         const std::string& key) {
  const std::regex fieldRegex(key + R"(\s*[:=]\s*([^\s,;\]\)]+))",
                              std::regex_constants::icase);
  std::smatch match;
  if (std::regex_search(content, match, fieldRegex) && match.size() > 1) {
    return Trim(match[1].str());
  }
  return std::nullopt;
}

bool EvidenceYes(const std::optional<std::string>& value) {
  if (!value.has_value()) {
    return false;
  }
  const auto normalized = text::ToLower(Trim(*value));
  return normalized == "true" || normalized == "yes" || normalized == "y" ||
         normalized == "1" || normalized == "complete" ||
         normalized == "completed";
}

bool EvidencePresent(const std::optional<std::string>& value) {
  return value.has_value() && !Trim(*value).empty() &&
         text::ToLower(Trim(*value)) != "unknown" &&
         text::ToLower(Trim(*value)) != "none";
}

Json::Value BranchConvergenceEvidence(const std::string& content) {
  Json::Value evidence(Json::objectValue);
  const auto target = EvidenceField(content, "target(?:_branch)?");
  const auto implementationCommit = EvidenceField(content, "implementation_commit");
  const auto reachable = EvidenceField(content, "reachable_from_target");
  const auto remotePublication = EvidenceField(content, "remote_publication");
  const auto sideBranch = EvidenceField(content, "side_branch");
  const auto nestedGitlink = EvidenceField(content, "nested_gitlink");
  const auto blocked = EvidenceField(content, "blocked_convergence");

  evidence["target_branch"] = target.value_or("unknown");
  evidence["implementation_commit"] = implementationCommit.value_or("unknown");
  evidence["reachable_from_target"] = reachable.value_or("unknown");
  evidence["remote_publication"] = remotePublication.value_or("unknown");
  evidence["side_branch"] = sideBranch.value_or("unknown");
  evidence["nested_gitlink"] = nestedGitlink.value_or("unknown");
  evidence["blocked_convergence"] = blocked.value_or("unknown");
  evidence["status"] = "unknown";

  const bool hasTarget = EvidencePresent(target);
  const bool hasImplementationCommit = EvidencePresent(implementationCommit);
  const bool targetReachable = EvidenceYes(reachable);
  const bool remotelyPublished = EvidenceYes(remotePublication) ||
                                 (remotePublication.has_value() &&
                                  remotePublication->find('/') != std::string::npos);
  const bool convergenceBlocked = EvidenceYes(blocked);
  const bool hasKnownSideBranch = EvidencePresent(sideBranch);
  const bool hasKnownNestedGitlink = EvidencePresent(nestedGitlink);

  evidence["has_target_branch"] = hasTarget;
  evidence["has_implementation_commit"] = hasImplementationCommit;
  evidence["target_reachable"] = targetReachable;
  evidence["remotely_published"] = remotelyPublished;
  evidence["has_side_branch"] = hasKnownSideBranch;
  evidence["has_nested_gitlink"] = hasKnownNestedGitlink;
  evidence["convergence_blocked"] = convergenceBlocked;
  evidence["missing"] = Json::arrayValue;
  if (!hasTarget) {
    evidence["missing"].append("target_branch");
  }
  if (!hasImplementationCommit) {
    evidence["missing"].append("implementation_commit");
  }
  if (!targetReachable) {
    evidence["missing"].append("reachable_from_target");
  }
  if (!remotelyPublished) {
    evidence["missing"].append("remote_publication");
  }
  evidence["complete"] = hasTarget && hasImplementationCommit && targetReachable &&
                         remotelyPublished && !convergenceBlocked;
  if (evidence["complete"].asBool()) {
    evidence["status"] = "complete";
  } else if (convergenceBlocked) {
    evidence["status"] = "blocked";
  } else if (hasTarget || hasImplementationCommit || targetReachable || remotelyPublished ||
             hasKnownSideBranch || hasKnownNestedGitlink) {
    evidence["status"] = "partial";
  }
  return evidence;
}

Json::Value MergeWarnings(const Json::Value& first, const Json::Value& second) {
  Json::Value merged(Json::arrayValue);
  if (first.isArray()) {
    for (const auto& warning : first) {
      merged.append(warning);
    }
  }
  if (second.isArray()) {
    for (const auto& warning : second) {
      merged.append(warning);
    }
  }
  return merged;
}

Json::Value EvidenceRef(const std::string& kind,
                        const std::string& ref,
                        const std::string& source) {
  Json::Value value(Json::objectValue);
  value["kind"] = kind;
  value["ref"] = ref;
  value["source"] = source;
  return value;
}

Json::Value WorklogEventFromLine(const std::string& line) {
  Json::Value event(Json::objectValue);
  event["timestamp"] = ExtractTimestamp(line);
  event["agent"] = ExtractAgent(line);
  event["kind"] = InferEventKind(line);
  event["text"] = line;
  return event;
}

Json::Value LastRelevantWorklog(const Json::Value& item) {
  Json::Value result(Json::objectValue);
  result["status"] = "missing";
  result["ref"] = WorklogRef(item);
  const auto lines = ExtractWorklogLines(item.get("content", "").asString());
  if (lines.empty()) {
    result["summary"] = "No worklog entries found.";
    return result;
  }

  auto selected = lines.back();
  for (auto it = lines.rbegin(); it != lines.rend(); ++it) {
    const auto kind = InferEventKind(*it);
    if (kind == "validation" || kind == "artifact" ||
        kind == "state-transition" || kind == "work-order") {
      selected = *it;
      break;
    }
  }

  result = WorklogEventFromLine(selected);
  result["status"] = "present";
  result["summary"] = selected;
  result["ref"] = WorklogRef(item);
  return result;
}

Json::Value AvailableEvidenceRefs(const Json::Value& item,
                                  const Json::Value& evidence,
                                  const bool hasPush,
                                  const bool hasBranchConvergence) {
  Json::Value refs(Json::arrayValue);
  const auto& signals = evidence["signals"];
  if (JsonBoolAt(signals, "validation")) {
    refs.append(EvidenceRef("validation", "validation signal", WorklogRef(item)));
  }
  if (JsonBoolAt(signals, "artifact")) {
    refs.append(EvidenceRef("artifact", "artifact signal", WorklogRef(item)));
  }
  if (JsonBoolAt(signals, "commit")) {
    refs.append(EvidenceRef("commit", "commit signal", WorklogRef(item)));
  }
  if (hasPush) {
    refs.append(EvidenceRef("push", "remote publication signal", WorklogRef(item)));
  }
  if (hasBranchConvergence) {
    refs.append(EvidenceRef("branch_convergence", "branch convergence signal", WorklogRef(item)));
  }
  const auto last = LastRelevantWorklog(item);
  if (last.get("status", "missing").asString() == "present") {
    refs.append(EvidenceRef("worklog", last.get("summary", "").asString(), WorklogRef(item)));
  }
  return refs;
}

bool HasStaleWorklogAfterDone(const Json::Value& item,
                              const Json::Value& lastWorklog) {
  if (text::ToLower(item.get("state", "").asString()) != "done") {
    return false;
  }
  const auto updatedDate = DatePrefix(item.get("updated", "").asString());
  const auto worklogDate = DatePrefix(lastWorklog.get("timestamp", "").asString());
  return !updatedDate.empty() && !worklogDate.empty() && worklogDate < updatedDate;
}

Json::Value DoneDetectorFinding(const Json::Value& item,
                                const Json::Value& evidence,
                                const std::string& reasonCode,
                                const std::string& severity,
                                const std::string& suggestedHumanAction,
                                const std::string& diagnosticStatus,
                                const Json::Value& lastWorklog,
                                const Json::Value& evidenceRefs) {
  Json::Value finding(Json::objectValue);
  finding["product"] = item.get("product", "").asString();
  finding["item_id"] = item.get("id", "").asString();
  finding["title"] = item.get("title", "").asString();
  finding["state"] = item.get("state", "").asString();
  finding["reason_code"] = reasonCode;
  finding["severity"] = severity;
  finding["last_relevant_worklog"] = lastWorklog;
  finding["available_evidence_refs"] = evidenceRefs;
  finding["missing_evidence"] = evidence["missing"];
  finding["evidence_score"] = evidence.get("score", 0U).asUInt64();
  finding["suggested_human_action"] = suggestedHumanAction;
  finding["diagnostic_status"] = diagnosticStatus;
  finding["advisory"] = true;
  finding["blocks_done"] = false;
  finding["mutation_allowed"] = false;
  finding["starts_agent"] = false;
  finding["dispatches_work"] = false;
  return finding;
}

Json::Value EvidenceQualityInputs(const Json::Value& item,
                                  const Json::Value& evidence,
                                  const Json::Value& evidenceRefs) {
  Json::Value inputs(Json::objectValue);
  inputs["commits"] = Json::arrayValue;
  inputs["validation"] = Json::arrayValue;
  inputs["artifacts"] = Json::arrayValue;
  inputs["worklogs"] = Json::arrayValue;
  inputs["dogfood"] = Json::arrayValue;
  inputs["falsifiers"] = Json::arrayValue;

  const auto& signals = evidence["signals"];
  if (JsonBoolAt(signals, "commit")) {
    inputs["commits"].append("commit signal in " + WorklogRef(item));
  }
  for (const auto& ref : evidenceRefs) {
    const auto kind = ref.get("kind", "").asString();
    Json::Value inputRef(Json::objectValue);
    inputRef["product"] = item.get("product", "").asString();
    inputRef["item_id"] = item.get("id", "").asString();
    inputRef["evidence_id"] = kind.empty() ? ref.get("ref", "").asString() : kind;
    if (kind == "validation") {
      inputs["validation"].append(inputRef);
    } else if (kind == "artifact") {
      inputs["artifacts"].append(inputRef);
    } else if (kind == "worklog" || kind == "push" || kind == "branch_convergence") {
      inputs["worklogs"].append(inputRef);
    }
  }
  return inputs;
}

std::string MissingEvidenceText(const Json::Value& missing) {
  std::vector<std::string> parts;
  if (missing.isArray()) {
    for (const auto& value : missing) {
      parts.push_back(value.asString());
    }
  }
  if (parts.empty()) {
    return "No deterministic evidence gap detected.";
  }
  std::ostringstream out;
  for (size_t i = 0; i < parts.size(); ++i) {
    if (i > 0) {
      out << ", ";
    }
    out << parts[i];
  }
  return out.str();
}

Json::Value EvidenceQualityRow(const Json::Value& item,
                               const Json::Value& evidence,
                               const Json::Value& lastWorklog,
                               const Json::Value& evidenceRefs,
                               const Json::Value& branchConvergence) {
  const auto state = text::ToLower(item.get("state", "").asString());
  const auto content = item.get("content", "").asString();
  const auto score = evidence.get("score", 0U).asUInt64();
  const bool done = state == "done" || state == "closed";
  const bool stale = HasStaleWorklogAfterDone(item, lastWorklog) ||
                     ContentContainsAny(content, {"stale", "drift", "outdated", "timed out"});
  const bool branchComplete = branchConvergence.get("complete", false).asBool();
  const bool hasBranchSignal = branchConvergence.get("status", "unknown").asString() != "unknown";

  std::string quality = "weak";
  std::string gap = "Evidence exists but is incomplete for the claim.";
  std::string action = "request_better_evidence";
  std::string wording = "Evidence exists, but a reviewer should request stronger proof before accepting high-risk claims.";
  std::string fallback = "Show weak evidence and link back to the worklog or artifact records.";
  Json::Value diagnostics(Json::arrayValue);
  diagnostics.append("Deterministic heuristic; not a proof or hidden score.");

  if (score == 0 && evidenceRefs.empty()) {
    quality = "missing";
    gap = "No durable validation, artifact, commit, or worklog evidence was found.";
    action = "request_evidence";
    wording = "Do not treat the claim as proven until durable evidence is attached.";
    fallback = "Surface the item for human evidence review.";
  } else if (stale) {
    quality = "stale";
    gap = "Evidence appears older than the item update or the text signals stale/drift risk.";
    action = "refresh_evidence";
    wording = "Evidence exists but should be refreshed before accepting the claim.";
    fallback = "Ask for current validation or an explicit accepted-risk note.";
  } else if (done && evidence.get("complete", false).asBool() && branchComplete) {
    quality = "strong";
    gap = "No deterministic evidence gap detected.";
    action = "review_as_sufficient";
    wording = "Evidence is sufficient for review unless new risks are known.";
    fallback = "Keep raw evidence refs visible so humans can challenge the classification.";
  } else if (done && !branchComplete && (JsonBoolAt(evidence["signals"], "commit") || hasBranchSignal)) {
    quality = "unclear";
    gap = "Source-control evidence exists, but branch convergence is incomplete or unknown: " +
          MissingEvidenceText(branchConvergence["missing"]);
    action = "ask_for_interpretation_or_narrower_claim";
    wording = "Evidence exists but does not clearly prove or disprove the claim.";
    fallback = "Ask for target branch, reachability, and remote publication evidence.";
  } else if (!evidence.get("complete", false).asBool()) {
    quality = score == 0 ? "missing" : "weak";
    gap = "Missing evidence: " + MissingEvidenceText(evidence["missing"]);
    action = quality == "missing" ? "request_evidence" : "request_better_evidence";
  }

  Json::Value row(Json::objectValue);
  row["schema"] = "kob.evidence.quality_classification.v1";
  row["product"] = item.get("product", "").asString();
  row["item_id"] = item.get("id", "").asString();
  row["title"] = item.get("title", "").asString();
  row["state"] = item.get("state", "").asString();
  row["claim"] = item.get("state", "").asString() + " claim for " +
                  item.get("id", "").asString() + ": " + item.get("title", "").asString();
  row["falsifier"] = "Can a reviewer find current validation, artifact/worklog, and source-control evidence for this claim?";
  row["evidence"] = evidenceRefs;
  row["evidence_summary"] = evidence;
  row["branch_convergence_evidence"] = branchConvergence;
  row["last_relevant_worklog"] = lastWorklog;
  row["verdict"] = quality;
  row["quality_state"] = quality;
  row["gap"] = gap;
  row["suggested_action"] = action;
  row["claim_ref"]["product"] = item.get("product", "").asString();
  row["claim_ref"]["item_id"] = item.get("id", "").asString();
  row["inputs"] = EvidenceQualityInputs(item, evidence, evidenceRefs);
  row["human_wording"] = wording;
  row["fallback_behavior"] = fallback;
  row["diagnostics"] = diagnostics;
  row["read_only"] = true;
  row["advisory"] = true;
  row["mutation_allowed"] = false;
  row["starts_agent"] = false;
  row["dispatches_work"] = false;
  return row;
}

std::string CollapseWhitespace(const std::string& value) {
  std::ostringstream out;
  bool pendingSpace = false;
  bool wrote = false;
  for (const unsigned char ch : value) {
    if (std::isspace(ch)) {
      pendingSpace = true;
      continue;
    }
    if (pendingSpace && wrote) {
      out << ' ';
    }
    out << static_cast<char>(ch);
    wrote = true;
    pendingSpace = false;
  }
  return Trim(out.str());
}

bool LooksLikeRawFilesystemPath(const std::string& value) {
  static const std::regex drivePath(R"([A-Za-z]:[\\/])");
  static const std::regex uncPath(R"(\\\\[^\\/\s]+[\\/])");
  static const std::regex unixPath(R"((^|\s)/(users|home|tmp|var|etc|mnt|workspace|work|private|volumes)/)",
                                  std::regex_constants::icase);
  const auto trimmed = Trim(value);
  const auto lowered = text::ToLower(trimmed);
  return std::regex_search(trimmed, drivePath) ||
         std::regex_search(trimmed, uncPath) ||
         std::regex_search(trimmed, unixPath) ||
         lowered.find("file://") != std::string::npos ||
         lowered.find("../") != std::string::npos ||
         lowered.find("..\\") != std::string::npos;
}

std::string BoundedHandoffText(const std::string& value, const size_t limit = 320) {
  auto out = CollapseWhitespace(value);
  if (out.size() > limit) {
    out = out.substr(0, limit - 3) + "...";
  }
  return out;
}

std::string StripHandoffListPrefix(std::string value) {
  value = Trim(value);
  while (!value.empty() && (value.front() == '-' || value.front() == '*' ||
                           value.front() == '+')) {
    value.erase(value.begin());
    value = Trim(value);
  }
  static const std::regex orderedPrefix(R"(^[0-9]+[.)]\s*)");
  value = std::regex_replace(value, orderedPrefix, "");
  while (value.size() >= 2 && value.front() == '`' && value.back() == '`') {
    value = Trim(value.substr(1, value.size() - 2));
  }
  return value;
}

std::string ExtractNamedSectionBody(const std::string& content,
                                    const std::vector<std::string>& names) {
  std::set<std::string> wanted;
  for (const auto& name : names) {
    wanted.insert(NormalizeSectionName(name));
  }

  std::ostringstream body;
  bool capturing = false;
  for (const auto& line : SplitLines(ExtractMarkdownBody(content))) {
    const auto trimmed = Trim(line);
    if (StartsWith(trimmed, "#")) {
      if (capturing) {
        break;
      }
      const auto titleStart = trimmed.find_first_not_of('#');
      if (titleStart == std::string::npos) {
        continue;
      }
      const auto sectionName = NormalizeSectionName(trimmed.substr(titleStart));
      capturing = wanted.count(sectionName) > 0;
      continue;
    }
    if (!capturing) {
      continue;
    }
    body << line << "\n";
  }
  return Trim(body.str());
}

Json::Value HandoffIssue(const std::string& code,
                         const std::string& severity,
                         const std::string& message,
                         const std::string& target,
                         const std::vector<std::string>& sourceFields) {
  Json::Value issue(Json::objectValue);
  issue["code"] = code;
  issue["severity"] = severity;
  issue["message"] = message;
  issue["target"] = target;
  issue["source_fields"] = MakeArray(sourceFields);
  return issue;
}

std::string FirstExternalValue(const Json::Value& item,
                               const std::vector<std::string>& keys) {
  const auto& external = item["external"];
  if (!external.isObject()) {
    return "";
  }
  for (const auto& key : keys) {
    if (external.isMember(key) && !IsEmptyLikeString(external[key].asString())) {
      return Trim(external[key].asString());
    }
  }
  return "";
}

std::string ExtractTargetRepoFromContent(const std::string& content) {
  static const std::regex targetRepoPattern(
      R"(^[-*]?\s*(?:target repo|target repository|repo|repository)\s*:\s*`?([^`\r\n]+?)`?\s*$)",
      std::regex_constants::icase);
  for (const auto& line : SplitLines(ExtractMarkdownBody(content))) {
    std::smatch match;
    const auto trimmed = Trim(line);
    if (std::regex_match(trimmed, match, targetRepoPattern) && match.size() > 1) {
      return StripHandoffListPrefix(match[1].str());
    }
  }
  return "";
}

std::string HandoffTargetRepo(const Json::Value& item) {
  auto repo = FirstExternalValue(
      item, {"target_repo", "target_repository", "repo", "repository",
             "repo_slug", "repository_slug"});
  if (repo.empty()) {
    repo = ExtractTargetRepoFromContent(item.get("content", "").asString());
  }
  return BoundedHandoffText(repo, 120);
}

Json::Value ExtractValidationCommands(const std::string& content) {
  Json::Value commands(Json::arrayValue);
  const auto validation = ExtractNamedSectionBody(
      content, {"Validation", "Validation Plan", "Validation Commands"});
  if (validation.empty()) {
    return commands;
  }
  for (const auto& line : SplitLines(validation)) {
    auto command = StripHandoffListPrefix(line);
    if (command.empty() || LooksLikeRawFilesystemPath(command)) {
      continue;
    }
    if (!ContentContainsAny(command, {"pixi run", "git diff --check", "quick-test",
                                     "build", "test", "smoke"})) {
      continue;
    }
    commands.append(BoundedHandoffText(command, 180));
    if (commands.size() >= 8) {
      break;
    }
  }
  return commands;
}

bool IsParentLevelHandoffType(const std::string& type) {
  return type == "Theme" || type == "Initiative" || type == "Epic" ||
         type == "Feature";
}

bool HasAnyBlockers(const Json::Value& blockers) {
  return blockers.isArray() && !blockers.empty();
}

Json::Value BuildHandoffReadinessRow(const Json::Value& item) {
  const auto product = item.get("product", "").asString();
  const auto itemId = item.get("id", "").asString();
  const auto type = item.get("type", "").asString();
  const auto state = item.get("state", "").asString();
  const auto loweredState = text::ToLower(state);
  const auto content = item.get("content", "").asString();
  const auto target = product + ":" + itemId;

  Json::Value row(Json::objectValue);
  row["schema"] = "kob.backboard.handoff_readiness.row.v1";
  row["product"] = product;
  row["item_id"] = itemId;
  row["title"] = item.get("title", "").asString();
  row["type"] = type;
  row["state"] = state;
  row["item_ref"] = MakeLogicalRef(product, itemId);
  row["blockers"] = Json::arrayValue;
  row["gaps"] = Json::arrayValue;
  row["diagnostics"] = Json::arrayValue;
  row["read_only"] = true;
  row["advisory"] = true;
  row["mutation_allowed"] = false;
  row["starts_agent"] = false;
  row["dispatches_work"] = false;
  row["creates_work_order_prompt"] = false;

  auto appendBlocker = [&](const std::string& code,
                           const std::string& message,
                           const std::vector<std::string>& sourceFields) {
    row["blockers"].append(HandoffIssue(code, "blocker", message, target, sourceFields));
  };
  auto appendGap = [&](const std::string& code,
                       const std::string& message,
                       const std::vector<std::string>& sourceFields) {
    row["gaps"].append(HandoffIssue(code, "gap", message, target, sourceFields));
  };
  auto previewText = [&](const std::string& raw,
                         const std::string& sourceField,
                         const size_t limit = 320) {
    if (LooksLikeRawFilesystemPath(raw)) {
      row["diagnostics"].append(HandoffIssue(
          "raw_filesystem_path_redacted", "gap",
          "A raw filesystem path was omitted from the handoff preview.",
          target, {sourceField}));
      return std::string{};
    }
    return BoundedHandoffText(raw, limit);
  };

  const auto repo = previewText(HandoffTargetRepo(item), "external.target_repo", 120);
  const auto goal = previewText(
      ExtractNamedSectionBody(content, {"Goal"}), "content.sections.Goal");
  const auto nonGoals = previewText(
      ExtractNamedSectionBody(content, {"Non-Goals", "Non Goals", "Do Not",
                                        "Non-Goals / Do Not"}),
      "content.sections.Non-Goals");
  const auto acceptanceCriteria = ExtractNamedSectionBody(
      content, {"Acceptance Criteria", "AC"});
  const auto validationCommands = ExtractValidationCommands(content);
  const auto expectedArtifact = previewText(
      ExtractNamedSectionBody(content, {"Expected Result Artifact",
                                        "Result Artifact", "Evidence Artifact",
                                        "Artifact"}),
      "content.sections.Expected Result Artifact");
  const auto reportingFormat = previewText(
      ExtractNamedSectionBody(content, {"Report", "Reporting",
                                        "Reporting Format"}),
      "content.sections.Report");

  row["handoff_preview"]["repo"] = repo;
  row["handoff_preview"]["item_id"] = itemId;
  row["handoff_preview"]["title"] = item.get("title", "").asString();
  row["handoff_preview"]["goal"] = goal;
  row["handoff_preview"]["non_goals"] = nonGoals;
  row["handoff_preview"]["validation_commands"] = validationCommands;
  row["handoff_preview"]["expected_result_artifact"] = expectedArtifact;
  row["handoff_preview"]["reporting_format"] = reportingFormat;

  if (loweredState != "ready") {
    appendBlocker("item_not_ready",
                  "Item is selected but is not in Ready state.",
                  {"state"});
  }
  if (repo.empty()) {
    appendBlocker("missing_target_repo",
                  "No bounded target repo metadata was found.",
                  {"external.target_repo", "content.target_repo"});
  }
  if (Trim(acceptanceCriteria).empty()) {
    appendBlocker("missing_acceptance_criteria",
                  "Acceptance Criteria section is missing or empty.",
                  {"content.sections.Acceptance Criteria"});
  }
  if (validationCommands.empty()) {
    appendBlocker("missing_validation_plan",
                  "Validation section does not list runnable validation commands.",
                  {"content.sections.Validation"});
  }
  if (goal.empty()) {
    appendGap("missing_goal",
              "Goal section is missing or empty.",
              {"content.sections.Goal"});
  }
  if (nonGoals.empty() ||
      ContentContainsAny(content, {"TBD", "to be decided", "unclear", "ambiguous"})) {
    appendBlocker("ambiguous_scope",
                  "Non-goals or do-not boundaries are missing or the item text signals ambiguity.",
                  {"content.sections.Non-Goals", "content"});
  }
  if (IsParentLevelHandoffType(type)) {
    appendBlocker("unsafe_parent_level_work",
                  "Parent-level Product Map items need a child work item before agent handoff.",
                  {"type"});
  }
  if (loweredState == "blocked" ||
      (item["links"].isObject() && item["links"]["blocked_by"].isArray() &&
       !item["links"]["blocked_by"].empty()) ||
      ContentContainsAny(content, {"blocked by", "blocker:"})) {
    appendBlocker("dependency_blocker_state",
                  "Dependency or blocker state must be cleared before handoff.",
                  {"state", "links.blocked_by", "content"});
  }
  if (ContentContainsAny(content, {"dirty", "untracked", "worktree", "git status",
                                  "overlap"})) {
    appendBlocker("workspace_risk_dirty_overlap",
                  "Item text signals workspace dirt or overlap risk.",
                  {"content"});
  }
  if (expectedArtifact.empty()) {
    appendGap("missing_expected_result_artifact",
              "Expected result artifact is not stated.",
              {"content.sections.Expected Result Artifact"});
  }
  if (reportingFormat.empty()) {
    appendBlocker("missing_reporting_format",
                  "Reporting format is not stated.",
                  {"content.sections.Report"});
  }

  const bool blocked = HasAnyBlockers(row["blockers"]);
  row["safe_to_handoff"] = !blocked;
  row["status"] = blocked ? "blocked" : "safe_candidate";
  row["recommended_human_action"] = blocked
      ? "fill_handoff_gaps_before_dispatch"
      : "review_preview_then_use_koa_or_ark_console_for_dispatch";
  row["blocker_count"] = static_cast<Json::UInt64>(row["blockers"].size());
  row["gap_count"] = static_cast<Json::UInt64>(row["gaps"].size());
  return row;
}

Json::Value ContextRef(const Json::Value& item) {
  Json::Value ref(Json::objectValue);
  ref["product"] = item.get("product", "").asString();
  ref["item_id"] = item.get("id", "").asString();
  if (item.isMember("uid") && !item["uid"].asString().empty()) {
    ref["uid"] = item["uid"].asString();
  }
  return ref;
}

Json::Value ContextSection(const std::string& summary,
                           const Json::Value& refs,
                           const std::string& confidence,
                           const std::vector<std::string>& notes = {}) {
  Json::Value section(Json::objectValue);
  section["summary"] = summary;
  section["refs"] = refs;
  section["confidence"] = confidence;
  section["notes"] = MakeArray(notes);
  return section;
}

Json::Value FirstRefs(const Json::Value& refs, const Json::ArrayIndex limit) {
  Json::Value out(Json::arrayValue);
  for (Json::ArrayIndex i = 0; i < refs.size() && i < limit; ++i) {
    out.append(refs[i]);
  }
  return out;
}

bool ItemMatchesTopic(const Json::Value& item, const std::string& topic) {
  if (topic.empty()) {
    return true;
  }
  return JsonStringContains(item["topic"], topic) ||
         JsonStringContains(item["id"], topic) ||
         JsonStringContains(item["title"], topic);
}

}  // namespace

BacklogWebviewService::BacklogWebviewService(std::filesystem::path productsRootPath)
    : productsRoot(std::move(productsRootPath)) {}

std::filesystem::path BacklogWebviewService::GetProductsRoot() const {
  return productsRoot;
}

bool BacklogWebviewService::IsValidProductName(const std::string& product) const {
  static const std::regex productRegex("^[A-Za-z0-9._-]+$");
  return std::regex_match(product, productRegex);
}

std::filesystem::path BacklogWebviewService::ProductRoot(
    const std::string& product) const {
  return productsRoot / product;
}

std::filesystem::path BacklogWebviewService::ResolveProductsPathFromInput(
    const std::filesystem::path& inputPath) {
  if (inputPath.empty()) {
    return {};
  }

  const auto directProducts = inputPath / "products";
  if (std::filesystem::exists(directProducts) &&
      std::filesystem::is_directory(directProducts)) {
    return directProducts;
  }

  if (inputPath.filename() == "products" && std::filesystem::exists(inputPath) &&
      std::filesystem::is_directory(inputPath)) {
    return inputPath;
  }

  const auto nestedProducts = inputPath / "_kano" / "backlog" / "products";
  if (std::filesystem::exists(nestedProducts) &&
      std::filesystem::is_directory(nestedProducts)) {
    return nestedProducts;
  }

  return {};
}

std::filesystem::file_time_type BacklogWebviewService::ScanLatestMtime(
    const std::filesystem::path& productRoot) const {
  auto latest = std::filesystem::file_time_type::min();
  const auto backlogRoot = productsRoot.parent_path();
  const std::vector<std::filesystem::path> roots = {
      productRoot / "items", productRoot / "decisions", backlogRoot / "topics",
      backlogRoot / "worksets"};

  for (const auto& root : roots) {
    if (!std::filesystem::exists(root)) {
      continue;
    }
    for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
      if (!entry.is_regular_file()) {
        continue;
      }
      const auto path = entry.path();
      const auto name = path.filename().string();
      const bool tracked = IsMarkdownItemFile(path) || name == "manifest.json";
      if (!tracked) {
        continue;
      }
      if (ShouldSkipPath(path)) {
        continue;
      }
      const auto mtime = entry.last_write_time();
      if (mtime > latest) {
        latest = mtime;
      }
    }
  }
  return latest;
}

bool BacklogWebviewService::ShouldLoad(const std::string& product,
                                       bool forceRefresh) {
  if (forceRefresh) {
    return true;
  }
  const auto it = cacheByProduct.find(product);
  if (it == cacheByProduct.end()) {
    return true;
  }

  const auto latest = ScanLatestMtime(ProductRoot(product));
  return latest > it->second.latestMtime;
}

bool BacklogWebviewService::IsMarkdownItemFile(const std::filesystem::path& path) {
  return path.extension() == ".md";
}

bool BacklogWebviewService::ShouldSkipPath(const std::filesystem::path& path) {
  const auto filename = path.filename().string();
  if (filename == "README.md") {
    return true;
  }
  if (filename.size() >= 9 &&
      filename.substr(filename.size() - 9) == ".index.md") {
    return true;
  }

  for (const auto& part : path) {
    if (part.string() == "_trash") {
      return true;
    }
  }

  return false;
}

std::vector<std::string> BacklogWebviewService::ResolveSelectedProducts(
    const std::vector<std::string>& requestedProducts) const {
  std::vector<std::string> selected;
  bool wantsAll = requestedProducts.empty();
  for (const auto& product : requestedProducts) {
    if (text::ToLower(product) == "all") {
      wantsAll = true;
      break;
    }
  }

  if (wantsAll) {
    if (!std::filesystem::exists(productsRoot)) {
      return selected;
    }
    for (const auto& entry : std::filesystem::directory_iterator(productsRoot)) {
      if (!entry.is_directory()) {
        continue;
      }
      const auto candidate = entry.path() / "items";
      if (std::filesystem::exists(candidate) && std::filesystem::is_directory(candidate)) {
        selected.push_back(entry.path().filename().string());
      }
    }
  } else {
    for (const auto& product : requestedProducts) {
      if (!IsValidProductName(product)) {
        continue;
      }
      const auto root = ProductRoot(product);
      if (std::filesystem::exists(root / "items")) {
        selected.push_back(product);
      }
    }
  }

  std::sort(selected.begin(), selected.end());
  selected.erase(std::unique(selected.begin(), selected.end()), selected.end());
  return selected;
}

std::unordered_map<std::string, std::vector<std::string>>
BacklogWebviewService::BuildTopicLookup() const {
  std::unordered_map<std::string, std::vector<std::string>> byRef;
  const auto topicsRoot = productsRoot.parent_path() / "topics";
  if (!std::filesystem::exists(topicsRoot)) {
    return byRef;
  }

  for (const auto& entry : std::filesystem::directory_iterator(topicsRoot)) {
    if (!entry.is_directory()) {
      continue;
    }
    const auto manifestPath = entry.path() / "manifest.json";
    if (!std::filesystem::exists(manifestPath)) {
      continue;
    }
    bool ok = false;
    std::string error;
    const auto manifest = ParseJsonFile(manifestPath, ok, error);
    if (!ok) {
      continue;
    }
    const auto topic = manifest.get("topic", entry.path().filename().string()).asString();
    if (!manifest.isMember("seed_items") || !manifest["seed_items"].isArray()) {
      continue;
    }
    for (const auto& seed : manifest["seed_items"]) {
      AppendUnique(byRef[seed.asString()], topic);
    }
  }
  return byRef;
}

std::string BacklogWebviewService::NormalizeTypeFromPath(
    const std::filesystem::path& itemPath, const std::string& declaredType) {
  if (!declaredType.empty()) {
    return NormalizeItemTypeName(declaredType);
  }

  const auto parent = itemPath.parent_path().parent_path().filename().string();
  if (parent == "initiative") {
    return "Initiative";
  }
  if (parent == "story" || parent == "userstory") {
    return "UserStory";
  }
  if (parent == "epic") {
    return "Epic";
  }
  if (parent == "feature") {
    return "Feature";
  }
  if (parent == "task") {
    return "Task";
  }
  if (parent == "subtask") {
    return "SubTask";
  }
  if (parent == "bug") {
    return "Bug";
  }
  if (parent == "issue") {
    return "Issue";
  }
  return "Unknown";
}

std::unordered_map<std::string, std::string>
BacklogWebviewService::ParseFrontmatterMap(const std::string& content, bool& ok,
                                           std::string& error) {
  std::unordered_map<std::string, std::string> result;
  ok = false;
  error.clear();

  const auto lines = SplitLines(content);
  if (lines.empty() || Trim(lines.front()) != "---") {
    error = "Missing frontmatter start marker";
    return result;
  }

  bool foundEnd = false;
  std::string currentKey;
  for (size_t i = 1; i < lines.size(); ++i) {
    const auto raw = lines[i];
    const auto trimmed = Trim(raw);
    if (trimmed == "---") {
      foundEnd = true;
      break;
    }
    if (trimmed.empty()) {
      continue;
    }

    const auto keyPos = raw.find(':');
    const bool likelyKeyLine = keyPos != std::string::npos &&
                               !raw.empty() && raw[0] != ' ' && raw[0] != '\t';
    if (likelyKeyLine) {
      currentKey = Trim(raw.substr(0, keyPos));
      auto value = Trim(raw.substr(keyPos + 1));
      result[currentKey] = NormalizeNullToken(Unquote(value));
      continue;
    }

    if (!currentKey.empty() && (StartsWith(raw, "  -") || StartsWith(raw, "- "))) {
      auto itemValue = Trim(raw);
      if (StartsWith(itemValue, "- ")) {
        itemValue = Trim(itemValue.substr(2));
      } else if (StartsWith(itemValue, "-")) {
        itemValue = Trim(itemValue.substr(1));
      } else if (StartsWith(itemValue, "  -")) {
        itemValue = Trim(itemValue.substr(3));
      }
      if (!itemValue.empty()) {
        if (!result[currentKey].empty()) {
          result[currentKey] += ",";
        }
        result[currentKey] += NormalizeNullToken(Unquote(itemValue));
      }
    }
  }

  if (!foundEnd) {
    error = "Missing frontmatter end marker";
    return result;
  }

  ok = true;
  return result;
}

ItemRecord BacklogWebviewService::ParseItem(const std::filesystem::path& itemPath,
                                            const std::filesystem::path& productRoot) {
  ItemRecord item;
  item.valid = false;
  item.sourceKind = "Item";
  item.relativePath =
      std::filesystem::relative(itemPath, productRoot).generic_string();

  bool fileOk = false;
  std::string readError;
  const auto content = ReadTextFile(itemPath, fileOk, readError);
  if (!fileOk) {
    item.parseError = readError;
    return item;
  }
  item.rawContent = content;

  bool ok = false;
  std::string error;
  auto map = ParseFrontmatterMap(content, ok, error);
  if (!ok) {
    item.parseError = error;
    return item;
  }

  item.id = map["id"];
  item.uid = map["uid"];
  item.type = NormalizeTypeFromPath(itemPath, map["type"]);
  item.title = map["title"];
  item.state = map["state"];
  item.priority = map["priority"];
  item.parent = map["parent"];
  item.owner = map["owner"];
  item.area = map["area"];
  item.iteration = map["iteration"];
  item.created = map["created"];
  item.updated = map["updated"];
  item.tags = ExtractFrontmatterList(content, "tags");
  item.decisions = ExtractFrontmatterList(content, "decisions");
  item.relates = ExtractFrontmatterList(content, "relates");
  item.blocks = ExtractFrontmatterList(content, "blocks");
  item.blockedBy = ExtractFrontmatterList(content, "blocked_by");
  item.external = ExtractFrontmatterMap(content, "external");

  if (item.id.empty()) {
    item.parseError = "Missing id";
    return item;
  }

  if (text::ToLower(item.id) == "null") {
    item.parseError = "Invalid id";
    return item;
  }

  if (item.title.empty()) {
    item.title = "(untitled)";
  }

  if (item.state.empty()) {
    item.state = "Proposed";
  }

  item.valid = true;
  return item;
}

ItemRecord BacklogWebviewService::ParseDecision(
    const std::filesystem::path& decisionPath,
    const std::filesystem::path& productRoot) {
  ItemRecord item;
  item.valid = false;
  item.sourceKind = "Decision";
  item.type = "ADR";
  item.relativePath =
      std::filesystem::relative(decisionPath, productRoot).generic_string();

  bool fileOk = false;
  std::string readError;
  const auto content = ReadTextFile(decisionPath, fileOk, readError);
  if (!fileOk) {
    item.parseError = readError;
    return item;
  }
  item.rawContent = content;

  bool ok = false;
  std::string error;
  auto map = ParseFrontmatterMap(content, ok, error);
  if (!ok) {
    item.parseError = error;
    return item;
  }

  item.id = map["id"];
  if (item.id.empty()) {
    item.id = decisionPath.stem().string();
  }
  item.title = map["title"];
  if (item.title.empty()) {
    item.title = decisionPath.stem().string();
  }
  item.state = map["status"];
  if (item.state.empty()) {
    item.state = "Proposed";
  }
  item.decisionStatus = map["decision_status"];
  if (!item.decisionStatus.empty()) {
    item.state = item.decisionStatus;
  }
  item.featureRefs = ExtractFrontmatterList(content, "feature_refs");
  item.acceptedOption = map["accepted_option"];
  item.rejectedOptions = ExtractFrontmatterList(content, "rejected_options");
  item.evidenceRefs = ExtractFrontmatterList(content, "evidence_refs");
  item.supersededBy = ExtractFrontmatterList(content, "superseded_by");
  item.revisitCondition = map["revisit_condition"];
  item.created = map["date"];
  item.updated = map["date"];
  item.valid = true;
  return item;
}

Json::Value BacklogWebviewService::ParseJsonFile(const std::filesystem::path& jsonPath,
                                                 bool& ok,
                                                 std::string& error) {
  ok = false;
  error.clear();
  bool readOk = false;
  std::string readError;
  const auto text = ReadTextFile(jsonPath, readOk, readError);
  if (!readOk) {
    error = readError;
    return Json::Value(Json::nullValue);
  }

  Json::CharReaderBuilder builder;
  std::string parseErrors;
  std::istringstream input(text);
  Json::Value root;
  if (!Json::parseFromStream(builder, input, &root, &parseErrors)) {
    error = parseErrors;
    return Json::Value(Json::nullValue);
  }
  ok = true;
  return root;
}

ItemRecord BacklogWebviewService::ParseTopicManifest(
    const std::filesystem::path& topicManifestPath,
    const std::filesystem::path& backlogRoot) {
  ItemRecord item;
  item.valid = false;
  item.sourceKind = "Topic";
  item.type = "Topic";
  item.relativePath =
      std::filesystem::relative(topicManifestPath, backlogRoot).generic_string();

  bool ok = false;
  std::string error;
  const auto manifest = ParseJsonFile(topicManifestPath, ok, error);
  if (!ok) {
    item.parseError = error;
    return item;
  }

  const auto slug = manifest.get("topic", topicManifestPath.parent_path().filename().string())
                        .asString();
  item.id = "TOPIC-" + slug;
  item.title = slug;
  item.state = manifest.get("status", "open").asString();
  item.created = manifest.get("created_at", "").asString();
  item.updated = manifest.get("updated_at", "").asString();

  bool readOk = false;
  std::string readError;
  const auto briefPath = topicManifestPath.parent_path() / "brief.md";
  if (std::filesystem::exists(briefPath)) {
    item.rawContent = ReadTextFile(briefPath, readOk, readError);
  }
  if (!readOk) {
    item.rawContent = ReadTextFile(topicManifestPath, readOk, readError);
  }
  item.valid = true;
  return item;
}

ItemRecord BacklogWebviewService::ParseWorksetManifest(
    const std::filesystem::path& worksetManifestPath,
    const std::filesystem::path& backlogRoot) {
  ItemRecord item;
  item.valid = false;
  item.sourceKind = "Workset";
  item.type = "Workset";
  item.relativePath =
      std::filesystem::relative(worksetManifestPath, backlogRoot).generic_string();

  bool ok = false;
  std::string error;
  const auto manifest = ParseJsonFile(worksetManifestPath, ok, error);
  if (!ok) {
    item.parseError = error;
    return item;
  }

  const auto name = manifest.get("name", worksetManifestPath.parent_path().filename().string())
                        .asString();
  item.id = "WORKSET-" + name;
  item.title = name;
  item.state = manifest.get("status", "open").asString();
  item.created = manifest.get("created_at", "").asString();
  item.updated = manifest.get("updated_at", "").asString();

  bool readOk = false;
  std::string readError;
  item.rawContent = ReadTextFile(worksetManifestPath, readOk, readError);
  item.valid = true;
  return item;
}

Json::Value BacklogWebviewService::ItemToJson(const ItemRecord& item,
                                              const bool includeContent) {
  Json::Value value(Json::objectValue);
  value["product"] = item.product;
  value["id"] = item.id;
  value["uid"] = item.uid;
  value["type"] = item.type;
  value["source_kind"] = item.sourceKind;
  value["title"] = item.title;
  value["state"] = item.state;
  value["priority"] = item.priority;
  value["parent"] = item.parent;
  value["owner"] = item.owner;
  value["area"] = item.area;
  value["iteration"] = item.iteration;
  value["topic"] = item.topic.empty() ? Json::Value(Json::nullValue)
                                      : Json::Value(item.topic);
  value["created"] = item.created;
  value["updated"] = item.updated;
  value["path"] = item.relativePath;
  value["valid"] = item.valid;
  value["gate_status"] = BuildGateStatus(item);
  value["tags"] = MakeArray(item.tags);
  value["decisions"] = MakeArray(item.decisions);
  value["decision_status"] = item.decisionStatus;
  value["feature_refs"] = MakeArray(item.featureRefs);
  value["accepted_option"] = item.acceptedOption;
  value["rejected_options"] = MakeArray(item.rejectedOptions);
  value["evidence_refs"] = MakeArray(item.evidenceRefs);
  value["superseded_by"] = MakeArray(item.supersededBy);
  value["revisit_condition"] = item.revisitCondition;
  value["external"] = Json::objectValue;
  for (const auto& [key, entry] : item.external) {
    value["external"][key] = entry;
  }
  const auto reviewer = AssignmentExternalValue(item, "reviewer");
  const auto ownerSource = AssignmentExternalValue(item, "owner_source");
  const auto reviewerSource = AssignmentExternalValue(item, "reviewer_source");
  value["assignment"] = Json::objectValue;
  value["assignment"]["assignee"] =
      IsEmptyLikeString(item.owner) ? Json::Value(Json::nullValue)
                                    : Json::Value(item.owner);
  value["assignment"]["reviewer"] =
      IsEmptyLikeString(reviewer) ? Json::Value(Json::nullValue)
                                  : Json::Value(reviewer);
  value["assignment"]["owner_source"] =
      IsEmptyLikeString(ownerSource) ? Json::Value(Json::nullValue)
                                     : Json::Value(ownerSource);
  value["assignment"]["reviewer_source"] =
      IsEmptyLikeString(reviewerSource) ? Json::Value(Json::nullValue)
                                        : Json::Value(reviewerSource);
  value["assignment"]["assignee_inherited"] =
      IsInheritedProductAssignmentSource(ownerSource);
  value["assignment"]["reviewer_inherited"] =
      IsInheritedProductAssignmentSource(reviewerSource);
  value["links"]["relates"] = Json::arrayValue;
  value["links"]["blocks"] = Json::arrayValue;
  value["links"]["blocked_by"] = Json::arrayValue;
  for (const auto& ref : item.relates) {
    value["links"]["relates"].append(ref);
  }
  for (const auto& ref : item.blocks) {
    value["links"]["blocks"].append(ref);
  }
  for (const auto& ref : item.blockedBy) {
    value["links"]["blocked_by"].append(ref);
  }
  if (!item.parseError.empty()) {
    value["parse_error"] = item.parseError;
  }
  if (includeContent) {
    value["content"] = item.rawContent;
  }
  return value;
}

std::string BacklogWebviewService::ToIsoString(
    const std::filesystem::file_time_type& value) {
  if (value == std::filesystem::file_time_type::min()) {
    return "";
  }
  const auto nowFile = std::filesystem::file_time_type::clock::now();
  const auto nowSys = std::chrono::system_clock::now();
  const auto converted =
      nowSys + std::chrono::duration_cast<std::chrono::system_clock::duration>(
                   value - nowFile);
  const std::time_t time = std::chrono::system_clock::to_time_t(converted);
  std::tm tm{};
#if defined(_WIN32)
  gmtime_s(&tm, &time);
#else
  gmtime_r(&time, &tm);
#endif
  char buffer[32] = {0};
  std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &tm);
  return buffer;
}

void BacklogWebviewService::LoadProduct(const std::string& product,
                                        bool forceRefresh) {
  if (!ShouldLoad(product, forceRefresh)) {
    return;
  }

  ProductCache productCache;
  const auto productRoot = ProductRoot(product);
  const auto itemsRoot = productRoot / "items";
  const auto topicLookup = BuildTopicLookup();
  productCache.latestMtime = ScanLatestMtime(productRoot);

  if (!std::filesystem::exists(itemsRoot)) {
    productCache.warnings.push_back("Missing items directory");
    cacheByProduct[product] = std::move(productCache);
    return;
  }

  for (const auto& entry : std::filesystem::recursive_directory_iterator(itemsRoot)) {
    if (!entry.is_regular_file()) {
      continue;
    }
    if (!IsMarkdownItemFile(entry.path()) || ShouldSkipPath(entry.path())) {
      continue;
    }

    auto item = ParseItem(entry.path(), productRoot);
    item.product = product;
    const auto uidTopicIt = topicLookup.find(item.uid);
    if (uidTopicIt != topicLookup.end()) {
      item.topic = JoinStrings(uidTopicIt->second, ", ");
    } else {
      const auto idTopicIt = topicLookup.find(item.id);
      if (idTopicIt != topicLookup.end()) {
        item.topic = JoinStrings(idTopicIt->second, ", ");
      }
    }
    const auto index = productCache.allItems.size();
    if (!item.valid) {
      productCache.warnings.push_back("Invalid item: " + item.relativePath +
                                      " - " + item.parseError);
    }
    productCache.allItems.push_back(std::move(item));
  }

  const auto decisionsRoot = productRoot / "decisions";
  if (std::filesystem::exists(decisionsRoot)) {
    for (const auto& entry : std::filesystem::recursive_directory_iterator(decisionsRoot)) {
      if (!entry.is_regular_file()) {
        continue;
      }
      if (!IsMarkdownItemFile(entry.path()) || ShouldSkipPath(entry.path())) {
        continue;
      }
      auto item = ParseDecision(entry.path(), productRoot);
      item.product = product;
      if (!item.valid) {
        productCache.warnings.push_back("Invalid decision: " + item.relativePath +
                                        " - " + item.parseError);
      }
      productCache.allItems.push_back(std::move(item));
    }
  }

  const auto backlogRoot = productsRoot.parent_path();
  const auto topicsRoot = backlogRoot / "topics";
  if (std::filesystem::exists(topicsRoot)) {
    for (const auto& entry : std::filesystem::directory_iterator(topicsRoot)) {
      if (!entry.is_directory()) {
        continue;
      }
      const auto manifestPath = entry.path() / "manifest.json";
      if (!std::filesystem::exists(manifestPath)) {
        continue;
      }
      auto item = ParseTopicManifest(manifestPath, backlogRoot);
      item.product = product;
      item.topic = item.title;
      if (!item.valid) {
        productCache.warnings.push_back("Invalid topic: " + item.relativePath +
                                        " - " + item.parseError);
      }
      productCache.allItems.push_back(std::move(item));
    }
  }

  const auto worksetsRoot = backlogRoot / "worksets";
  if (std::filesystem::exists(worksetsRoot)) {
    for (const auto& entry : std::filesystem::directory_iterator(worksetsRoot)) {
      if (!entry.is_directory()) {
        continue;
      }
      const auto manifestPath = entry.path() / "manifest.json";
      if (!std::filesystem::exists(manifestPath)) {
        continue;
      }
      auto item = ParseWorksetManifest(manifestPath, backlogRoot);
      item.product = product;
      if (!item.valid) {
        productCache.warnings.push_back("Invalid workset: " + item.relativePath +
                                        " - " + item.parseError);
      }
      productCache.allItems.push_back(std::move(item));
    }
  }

  for (size_t i = 0; i < productCache.allItems.size(); ++i) {
    const auto& item = productCache.allItems[i];
    if (!item.id.empty()) {
      productCache.idIndexes[item.id].push_back(i);
    }
  }

  for (const auto& [id, indexes] : productCache.idIndexes) {
    if (indexes.empty()) {
      continue;
    }
    auto primary = indexes.front();
    for (const auto index : indexes) {
      const auto& candidate = productCache.allItems[index];
      const auto& current = productCache.allItems[primary];
      if (candidate.updated > current.updated) {
        primary = index;
      }
      if (candidate.updated == current.updated && candidate.relativePath < current.relativePath) {
        primary = index;
      }
    }
    productCache.primaryById[id] = primary;
  }

  cacheByProduct[product] = std::move(productCache);
}

Json::Value BacklogWebviewService::ListProducts() {
  Json::Value data(Json::arrayValue);
  if (!std::filesystem::exists(productsRoot)) {
    return data;
  }

  std::vector<std::string> products;
  for (const auto& entry : std::filesystem::directory_iterator(productsRoot)) {
    if (!entry.is_directory()) {
      continue;
    }
    const auto candidate = entry.path() / "items";
    if (std::filesystem::exists(candidate) && std::filesystem::is_directory(candidate)) {
      products.push_back(entry.path().filename().string());
    }
  }
  std::sort(products.begin(), products.end());
  for (const auto& product : products) {
    data.append(product);
  }
  return data;
}

Json::Value BacklogWebviewService::ListItems(const std::string& product,
                                             bool forceRefresh) {
  if (product.empty() || text::ToLower(product) == "all" ||
      product.find(',') != std::string::npos) {
    ItemQueryOptions options;
    options.products = SplitCsv(product);
    options.forceRefresh = forceRefresh;
    return QueryItems(options);
  }

  Json::Value response(Json::objectValue);
  response["items"] = Json::arrayValue;
  response["warnings"] = Json::arrayValue;
  if (!IsValidProductName(product)) {
    response["error"] = "Invalid product name";
    return response;
  }

  LoadProduct(product, forceRefresh);
  const auto cacheIt = cacheByProduct.find(product);
  if (cacheIt == cacheByProduct.end()) {
    response["error"] = "Product not found";
    return response;
  }

  const auto& productCache = cacheIt->second;
  for (const auto& warning : productCache.warnings) {
    response["warnings"].append(warning);
  }

  for (const auto& [id, primaryIndex] : productCache.primaryById) {
    const auto& item = productCache.allItems[primaryIndex];
    auto value = ItemToJson(item);
    const auto duplicateIt = productCache.idIndexes.find(id);
    if (duplicateIt != productCache.idIndexes.end()) {
      value["duplicate_count"] =
          static_cast<Json::UInt64>(duplicateIt->second.size());
    }
    response["items"].append(value);
  }

  response["cached_at"] = ToIsoString(productCache.latestMtime);
  response["total"] = static_cast<Json::UInt64>(response["items"].size());
  response["limit"] = static_cast<Json::UInt64>(response["items"].size());
  response["offset"] = 0U;
  return response;
}

Json::Value BacklogWebviewService::QueryItems(const ItemQueryOptions& options) {
  Json::Value response(Json::objectValue);
  response["items"] = Json::arrayValue;
  response["products"] = Json::arrayValue;
  response["warnings"] = Json::arrayValue;

  const auto selectedProducts = ResolveSelectedProducts(options.products);
  for (const auto& product : selectedProducts) {
    response["products"].append(product);
  }

  const size_t maxLimit = 1000;
  const size_t limit = std::min(options.limit == 0 ? size_t{200} : options.limit, maxLimit);
  const size_t offset = options.offset;
  const auto textFilter = Trim(options.text);

  std::vector<Json::Value> matches;
  std::unordered_set<std::string> emittedSharedItems;
  for (const auto& product : selectedProducts) {
    LoadProduct(product, options.forceRefresh);
    const auto cacheIt = cacheByProduct.find(product);
    if (cacheIt == cacheByProduct.end()) {
      response["warnings"].append("Product not found: " + product);
      continue;
    }

    const auto& productCache = cacheIt->second;
    for (const auto& warning : productCache.warnings) {
      response["warnings"].append(product + ": " + warning);
    }

    for (const auto& [id, primaryIndex] : productCache.primaryById) {
      const auto& item = productCache.allItems[primaryIndex];
      if (!ContainsToken(options.types, item.type)) {
        continue;
      }
      if (!ContainsToken(options.states, item.state)) {
        continue;
      }
      if (!MatchesAssignmentFilters(options, item)) {
        continue;
      }
      if (item.sourceKind == "Topic" || item.sourceKind == "Workset") {
        const auto key = item.sourceKind + "\n" + item.id;
        if (!emittedSharedItems.insert(key).second) {
          continue;
        }
      }
      if (!textFilter.empty() &&
          !text::ContainsCaseInsensitive(item.id, textFilter) &&
          !text::ContainsCaseInsensitive(item.title, textFilter) &&
          !text::ContainsCaseInsensitive(item.rawContent, textFilter) &&
          !text::ContainsCaseInsensitive(item.product, textFilter) &&
          !text::ContainsCaseInsensitive(item.topic, textFilter)) {
        continue;
      }

      auto value = ItemToJson(item);
      const auto duplicateIt = productCache.idIndexes.find(id);
      if (duplicateIt != productCache.idIndexes.end()) {
        value["duplicate_count"] =
            static_cast<Json::UInt64>(duplicateIt->second.size());
      }
      matches.push_back(value);
    }
  }

  std::sort(matches.begin(), matches.end(), [](const Json::Value& left,
                                               const Json::Value& right) {
    const auto lp = left["product"].asString();
    const auto rp = right["product"].asString();
    if (lp != rp) {
      return lp < rp;
    }
    return left["id"].asString() < right["id"].asString();
  });

  response["total"] = static_cast<Json::UInt64>(matches.size());
  response["limit"] = static_cast<Json::UInt64>(limit);
  response["offset"] = static_cast<Json::UInt64>(offset);
  const auto end = std::min(matches.size(), offset + limit);
  if (offset < matches.size()) {
    for (size_t i = offset; i < end; ++i) {
      response["items"].append(matches[i]);
    }
  }
  return response;
}

Json::Value BacklogWebviewService::GetItem(const std::string& product,
                                           const std::string& id,
                                           bool forceRefresh) {
  if (product.empty() || text::ToLower(product) == "all" ||
      product.find(',') != std::string::npos) {
    const auto products = ResolveSelectedProducts(SplitCsv(product));
    for (const auto& selectedProduct : products) {
      auto data = GetItem(selectedProduct, id, forceRefresh);
      if (!data.isMember("error")) {
        return data;
      }
    }
    Json::Value response(Json::objectValue);
    response["error"] = "Item not found";
    return response;
  }

  Json::Value response(Json::objectValue);
  if (!IsValidProductName(product)) {
    response["error"] = "Invalid product name";
    return response;
  }

  auto indexDiagnostics = MakeExactDetailIndexDiagnostics(product, id);
  const auto productRoot = ProductRoot(product);
  const auto indexPath = productRoot / ".cache" / "index" / "backlog.db";
  if (forceRefresh) {
    AppendIndexEvent(indexDiagnostics, "per_product_refresh",
                     "Force refresh requested; using the product markdown cache path.");
  } else if (!std::filesystem::exists(indexPath)) {
    indexDiagnostics["status"] = "cold_index_build";
    AppendIndexEvent(indexDiagnostics, "cold_index_build",
                     "Product index is unavailable; a future index build can enable the exact-detail fast path.");
  } else {
    const auto latestSourceMtime = ScanLatestMtime(productRoot);
    const auto indexMtime = std::filesystem::last_write_time(indexPath);
    if (latestSourceMtime != std::filesystem::file_time_type::min() &&
        indexMtime < latestSourceMtime) {
      indexDiagnostics["status"] = "stale_index_fallback";
      AppendIndexEvent(indexDiagnostics, "stale_index_fallback",
                       "Product index is older than source markdown; falling back to product refresh.");
    } else {
      try {
        kano::backlog_ops::BacklogIndex index(indexPath);
        const auto indexedPath = index.get_path_by_id(id);
        if (!indexedPath) {
          indexDiagnostics["status"] = "warm_index_miss";
          AppendIndexEvent(indexDiagnostics, "warm_index_miss",
                           "Warm product index did not contain the requested item id.");
        } else if (!PathIsInsideRoot(*indexedPath, productRoot)) {
          indexDiagnostics["status"] = "stale_index_fallback";
          AppendIndexEvent(indexDiagnostics, "stale_index_fallback",
                           "Indexed item path is outside the active product root; falling back to product refresh.");
        } else if (!std::filesystem::exists(*indexedPath)) {
          indexDiagnostics["status"] = "stale_index_fallback";
          AppendIndexEvent(indexDiagnostics, "stale_index_fallback",
                           "Indexed item path no longer exists; falling back to product refresh.");
        } else if (!IsMarkdownItemFile(*indexedPath) || ShouldSkipPath(*indexedPath)) {
          indexDiagnostics["status"] = "stale_index_fallback";
          AppendIndexEvent(indexDiagnostics, "stale_index_fallback",
                           "Indexed item path is not an active item markdown file; falling back to product refresh.");
        } else {
          auto item = ParseItem(*indexedPath, productRoot);
          item.product = product;
          if (!item.valid || item.id != id) {
            indexDiagnostics["status"] = "stale_index_fallback";
            AppendIndexEvent(indexDiagnostics, "stale_index_fallback",
                             "Indexed item file no longer matches the requested id; falling back to product refresh.");
          } else {
            Json::Value indexedResponse(Json::objectValue);
            indexDiagnostics["status"] = "warm_index_hit";
            indexDiagnostics["used_index"] = true;
            AppendIndexEvent(indexDiagnostics, "warm_index_hit",
                             "Exact item detail resolved through the product index without product cache refresh.");
            indexedResponse["item"] = ItemToJson(item, true);
            indexedResponse["duplicates"] = Json::arrayValue;
            indexedResponse["duplicates"].append(ItemToJson(item));
            indexedResponse["index_diagnostics"] = indexDiagnostics;
            return indexedResponse;
          }
        }
      } catch (const std::exception& error) {
        indexDiagnostics["status"] = "stale_index_fallback";
        AppendIndexEvent(indexDiagnostics, "stale_index_fallback",
                         std::string("Product index could not be read; falling back to product refresh: ") + error.what());
      }
    }
  }

  LoadProduct(product, forceRefresh);
  const auto cacheIt = cacheByProduct.find(product);
  if (cacheIt == cacheByProduct.end()) {
    response["error"] = "Product not found";
    response["index_diagnostics"] = indexDiagnostics;
    return response;
  }

  const auto& productCache = cacheIt->second;
  const auto primaryIt = productCache.primaryById.find(id);
  if (primaryIt == productCache.primaryById.end()) {
    response["error"] = "Item not found";
    response["index_diagnostics"] = indexDiagnostics;
    return response;
  }

  response["item"] = ItemToJson(productCache.allItems[primaryIt->second], true);
  response["duplicates"] = Json::arrayValue;
  const auto allIt = productCache.idIndexes.find(id);
  if (allIt != productCache.idIndexes.end()) {
    for (const auto index : allIt->second) {
      response["duplicates"].append(ItemToJson(productCache.allItems[index]));
    }
  }
  if (!indexDiagnostics["used_index"].asBool()) {
    indexDiagnostics["fallback_used"] = true;
    indexDiagnostics["status"] = "per_product_refresh";
    AppendIndexEvent(indexDiagnostics, "per_product_refresh",
                     "Exact item detail used the bounded product markdown cache fallback.");
  }
  response["index_diagnostics"] = indexDiagnostics;
  return response;
}

Json::Value BacklogWebviewService::RecommendCapabilityRoute(
    const std::string& product,
    const std::string& itemId,
    bool forceRefresh) {
  if (Trim(itemId).empty()) {
    return MakeError("capability_route.item_required",
                     "pass item or item_id for capability route lookup");
  }

  auto detail = GetItem(product.empty() ? "all" : product, itemId, forceRefresh);
  if (detail.isMember("error")) {
    return detail;
  }

  const auto item = detail["item"];
  const auto itemType = item.get("type", "").asString();
  const auto declarations = CapabilityRouteDeclarations(item);
  Json::Value response(Json::objectValue);
  response["product"] = item.get("product", product).asString();
  response["item_id"] = item.get("id", itemId).asString();
  response["item_type"] = itemType;
  response["item_title"] = item.get("title", "").asString();
  response["status"] = "no_route";
  response["route"] = Json::Value(Json::nullValue);
  response["alternatives"] = Json::arrayValue;
  response["warnings"] = Json::arrayValue;
  response["capability_declarations"] = MakeArray(declarations);
  response["missing_capability_metadata"] = declarations.empty();
  response["ambiguous_capability_data"] = false;
  response["read_only"] = true;
  response["mutation_allowed"] = false;
  response["starts_agent"] = false;
  response["dispatches_work"] = false;

  for (const auto& declaration : declarations) {
    const auto rule = CapabilityRuleForToken(declaration);
    const auto sourceField = RouteDeclarationSourceField(item, declaration);
    if (!rule.has_value()) {
      response["warnings"].append(CapabilityWarning(
          "capability_route.unknown_declaration",
          "Capability declaration does not match a known deterministic route: " + declaration,
          {sourceField}));
      continue;
    }
    if (!RouteTypeMatches(*rule, itemType)) {
      response["warnings"].append(CapabilityWarning(
          "capability_route.type_mismatch",
          "Capability declaration " + declaration + " does not support item type " + itemType,
          {sourceField, "type"}));
      continue;
    }
    response["alternatives"].append(CapabilityRouteToJson(
        *rule, item, "high",
        "Explicit capability metadata selects " + rule->skill + ".",
        {sourceField, "type"}));
  }

  if (response["alternatives"].empty() && declarations.empty()) {
    const auto searchable = CapabilitySearchText(item);
    for (const auto& rule : CapabilityRouteRules()) {
      if (!RouteTypeMatches(rule, itemType)) {
        continue;
      }
      if (ContentContainsAny(searchable, rule.keywords)) {
        response["alternatives"].append(CapabilityRouteToJson(
            rule, item, "medium",
            "Deterministic keyword signals match " + rule.skill + ".",
            {"title", "content", "tags", "external", "type"}));
      }
    }
  }

  if (response["alternatives"].size() == 1) {
    response["route"] = response["alternatives"][0];
    response["status"] = "routed";
    return response;
  }

  if (response["alternatives"].size() > 1) {
    response["status"] = "ambiguous";
    response["ambiguous_capability_data"] = true;
    response["warnings"].append(CapabilityWarning(
        "capability_route.ambiguous",
        "Multiple deterministic capability routes match; choose one before starting work.",
        declarations.empty() ? std::vector<std::string>{"title", "content", "tags", "external", "type"}
                             : std::vector<std::string>{"external.capability_route", "type"}));
    return response;
  }

  if (IsCommonRoutableType(itemType)) {
    response["status"] = "fallback";
    response["route"] = FallbackCapabilityRoute(item);
    response["warnings"].append(CapabilityWarning(
        "capability_route.missing_metadata",
        "No capability metadata matched this common item type; using the native KOB work-item fallback.",
        {"type", "product", "item_id", "external.capability_route"}));
    return response;
  }

  response["warnings"].append(CapabilityWarning(
      "capability_route.no_route",
      "No deterministic capability route matched this item type or metadata.",
      {"type", "external.capability_route"}));
  return response;
}

Json::Value BacklogWebviewService::BuildTree(const std::string& product,
                                             bool forceRefresh) {
  ItemQueryOptions options;
  options.products = SplitCsv(product);
  options.forceRefresh = forceRefresh;
  return BuildTree(options);
}

Json::Value BacklogWebviewService::BuildTree(const ItemQueryOptions& options) {
  Json::Value response(Json::objectValue);
  response["roots"] = Json::arrayValue;
  response["warnings"] = Json::arrayValue;

  auto itemsResponse = QueryItems(options);
  if (itemsResponse.isMember("error")) {
    response["error"] = itemsResponse["error"];
    return response;
  }

  std::map<std::string, Json::Value> selectedItemsByKey;
  std::map<std::string, Json::Value> navigationByKey;
  for (const auto& item : itemsResponse["items"]) {
    const auto id = item.get("id", "").asString();
    const auto product = item.get("product", "").asString();
    if (!id.empty() && !product.empty()) {
      selectedItemsByKey[ProductItemKey(product, id)] = item;
    }
  }

  for (const auto& item : itemsResponse["items"]) {
    const auto id = item.get("id", "").asString();
    const auto product = item.get("product", "").asString();
    const auto parent = item.get("parent", "").asString();
    if (id.empty() || product.empty() || parent.empty()) {
      continue;
    }
    const auto parentKey = ProductItemKey(product, parent);
    if (selectedItemsByKey.find(parentKey) != selectedItemsByKey.end()) {
      AppendNavigationRef(navigationByKey[parentKey], "related_item_refs",
                          MakeLogicalRef(product, id));
    }
  }

  for (const auto& item : itemsResponse["items"]) {
    if (item.get("type", "").asString() != "ADR") {
      continue;
    }
    const auto adrId = item.get("id", "").asString();
    const auto adrProduct = item.get("product", "").asString();
    if (adrId.empty() || adrProduct.empty()) {
      continue;
    }
    const auto adrRef = MakeLogicalRef(adrProduct, "", adrId);
    for (const auto& featureRefValue : item["feature_refs"]) {
      const auto [featureProduct, featureId] =
          SplitReferenceProduct(featureRefValue.asString(), adrProduct);
      if (featureId.empty()) {
        continue;
      }
      const auto featureKey = ProductItemKey(featureProduct, featureId);
      const auto featureIt = selectedItemsByKey.find(featureKey);
      if (featureIt == selectedItemsByKey.end()) {
        continue;
      }
      AppendNavigationRef(navigationByKey[featureKey], "adr_refs", adrRef);
      for (const auto& evidenceRefValue : item["evidence_refs"]) {
        const auto [evidenceProduct, evidenceId] =
            SplitReferenceProduct(evidenceRefValue.asString(), adrProduct);
        if (evidenceId.empty()) {
          continue;
        }
        const auto evidenceKey = ProductItemKey(evidenceProduct, evidenceId);
        if (selectedItemsByKey.find(evidenceKey) != selectedItemsByKey.end()) {
          AppendNavigationRef(navigationByKey[featureKey], "evidence_refs",
                              MakeLogicalRef(evidenceProduct, evidenceId));
        } else {
          AppendNavigationRef(
              navigationByKey[featureKey], "diagnostics",
              ProductMapDiagnostic(
                  "missing_ref", ProductMapNodeId("evidence", evidenceId),
                  "ADR evidence ref is not present in the selected Product Map scope.",
                  {adrRef}));
        }
      }
      const auto decisionStatus = text::ToLower(item.get("decision_status", "").asString());
      if (decisionStatus == "stale" || decisionStatus == "revisit_needed") {
        AppendNavigationRef(
            navigationByKey[featureKey], "diagnostics",
            ProductMapDiagnostic(
                "stale_ref", ProductMapNodeId("adr", adrId),
                "ADR lifecycle status requires review before trusting this Product Map link.",
                {adrRef}));
      }
    }
  }

  auto makeKey = [](const Json::Value& item) {
    return ProductItemKey(item["product"].asString(), item["id"].asString());
  };
  auto makeParentKey = [](const Json::Value& item) {
    return ProductItemKey(item["product"].asString(), item["parent"].asString());
  };

  std::unordered_map<std::string, Json::Value> byId;
  std::unordered_map<std::string, std::vector<std::string>> childIds;
  std::set<std::string> allIds;

  for (const auto& item : itemsResponse["items"]) {
    const auto type = item["type"].asString();
    if (type != "Initiative" && type != "Epic" && type != "Feature" && type != "UserStory" &&
        type != "Task" && type != "SubTask" && type != "Bug" && type != "Issue" && type != "Theme" &&
        type != "Topic") {
      continue;
    }
    const auto id = item["id"].asString();
    if (id.empty()) {
      continue;
    }
    const auto key = makeKey(item);
    allIds.insert(key);
    Json::Value node(Json::objectValue);
    node["id"] = id;
    node["product"] = item["product"].asString();
    node["title"] = item["title"].asString();
    node["type"] = item["type"].asString();
    node["state"] = item["state"].asString();
    node["parent"] = item["parent"].asString();
    node["topic"] = item["topic"];
    node["assignment"] = item["assignment"];
    node["children"] = Json::arrayValue;
    const auto navIt = navigationByKey.find(key);
    if (navIt != navigationByKey.end() && NavigationHasContent(navIt->second)) {
      node["navigation"] = NormalizeNavigation(navIt->second);
    }
    byId[key] = node;
  }

  for (const auto& item : itemsResponse["items"]) {
    const auto type = item["type"].asString();
    if (type != "Initiative" && type != "Epic" && type != "Feature" && type != "UserStory" &&
        type != "Task" && type != "SubTask" && type != "Bug" && type != "Issue" && type != "Theme" &&
        type != "Topic") {
      continue;
    }
    const auto id = item["id"].asString();
    if (id.empty()) {
      continue;
    }
    const auto parent = item["parent"].asString();
    if (!parent.empty()) {
      childIds[makeParentKey(item)].push_back(makeKey(item));
      if (!allIds.count(makeParentKey(item))) {
        response["warnings"].append("Orphan parent missing for item " + id +
                                     ": " + parent);
      }
    }
  }

  std::set<std::string> visiting;
  std::set<std::string> visited;
  std::function<void(Json::Value&, const std::string&)> attachChildren;
  attachChildren = [&](Json::Value& node, const std::string& nodeKey) {
    visiting.insert(nodeKey);
    visited.insert(nodeKey);

    for (const auto& childKey : childIds[nodeKey]) {
      if (!byId.count(childKey)) {
        continue;
      }
      if (visiting.count(childKey)) {
        response["warnings"].append("Cycle detected at " + childKey);
        continue;
      }
      auto child = byId[childKey];
      attachChildren(child, childKey);
      node["children"].append(child);
    }

    visiting.erase(nodeKey);
  };

  for (const auto& item : itemsResponse["items"]) {
    const auto type = item["type"].asString();
    if (type != "Initiative" && type != "Epic" && type != "Feature" && type != "UserStory" &&
        type != "Task" && type != "SubTask" && type != "Bug" && type != "Issue" && type != "Theme" &&
        type != "Topic") {
      continue;
    }
    const auto id = item["id"].asString();
    if (id.empty()) {
      continue;
    }
    const auto parent = item["parent"].asString();
    const auto key = makeKey(item);
    const bool isRoot = parent.empty() || !allIds.count(makeParentKey(item));
    if (!isRoot || visited.count(key)) {
      continue;
    }
    auto root = byId[key];
    attachChildren(root, key);
    response["roots"].append(root);
  }

  for (const auto& warning : itemsResponse["warnings"]) {
    response["warnings"].append(warning.asString());
  }

  return response;
}

Json::Value BacklogWebviewService::BuildKanban(const std::string& product,
                                               bool forceRefresh) {
  ItemQueryOptions options;
  options.products = SplitCsv(product);
  options.forceRefresh = forceRefresh;
  return BuildKanban(options);
}

Json::Value BacklogWebviewService::BuildKanban(const ItemQueryOptions& options) {
  Json::Value response(Json::objectValue);
  response["lanes"] = Json::objectValue;
  response["lanes"]["Backlog"] = Json::arrayValue;
  response["lanes"]["Doing"] = Json::arrayValue;
  response["lanes"]["Blocked"] = Json::arrayValue;
  response["lanes"]["Review"] = Json::arrayValue;
  response["lanes"]["Done"] = Json::arrayValue;
  response["warnings"] = Json::arrayValue;

  auto itemsResponse = QueryItems(options);
  if (itemsResponse.isMember("error")) {
    response["error"] = itemsResponse["error"];
    return response;
  }

  for (const auto& item : itemsResponse["items"]) {
    const auto state = item["state"].asString();
    std::string lane = "Backlog";
    if (state == "InProgress") {
      lane = "Doing";
    } else if (state == "Blocked" || text::ToLower(state) == "blocked") {
      lane = "Blocked";
    } else if (state == "Review" || text::ToLower(state) == "review") {
      lane = "Review";
    } else if (state == "Done" || text::ToLower(state) == "done" ||
               text::ToLower(state) == "closed") {
      lane = "Done";
    } else if (text::ToLower(state) == "inprogress" ||
               text::ToLower(state) == "active") {
      lane = "Doing";
    }

    response["lanes"][lane].append(item);
  }

  for (const auto& warning : itemsResponse["warnings"]) {
    response["warnings"].append(warning.asString());
  }
  return response;
}

Json::Value BacklogWebviewService::ListSavedViews() {
  Json::Value response(Json::objectValue);
  response["views"] = Json::arrayValue;
  for (const auto& view : SavedViews()) {
    response["views"].append(SavedViewToJson(view));
  }
  response["read_only"] = false;
  response["review_decisions_enabled"] = true;
  return response;
}

Json::Value BacklogWebviewService::RunKobql(const std::string& query,
                                            const ItemQueryOptions& options) {
  Json::Value response(Json::objectValue);
  response["kobql"] = Trim(query);
  response["read_only"] = true;
  response["unsupported_tokens"] = Json::arrayValue;

  ItemQueryOptions parsed = options;
  if (parsed.limit == 0) {
    parsed.limit = 200;
  }
  std::vector<std::string> topicFilters;
  std::vector<std::string> textFilters;

  for (const auto& token : TokenizeQuery(query)) {
    const auto separator = token.find(':');
    if (separator == std::string::npos) {
      response["unsupported_tokens"].append(token);
      continue;
    }
    const auto key = text::ToLower(Trim(token.substr(0, separator)));
    const auto value = Trim(token.substr(separator + 1));
    if (value.empty()) {
      response["unsupported_tokens"].append(token);
      continue;
    }
    if (key == "product") {
      parsed.products.push_back(value);
    } else if (key == "state") {
      parsed.states.push_back(value);
    } else if (key == "type") {
      parsed.types.push_back(value);
    } else if (key == "text" || key == "q") {
      textFilters.push_back(value);
    } else if (key == "topic") {
      topicFilters.push_back(value);
    } else {
      response["unsupported_tokens"].append(token);
    }
  }

  if (!response["unsupported_tokens"].empty()) {
    response["error"] = "Unsupported KOBQL token";
    return response;
  }

  if (!textFilters.empty()) {
    parsed.text = JoinStrings(textFilters, " ");
  }

  auto items = QueryItems(parsed);
  if (items.isMember("error")) {
    return items;
  }

  if (!topicFilters.empty()) {
    Json::Value filtered(Json::arrayValue);
    for (const auto& item : items["items"]) {
      bool matches = true;
      for (const auto& topic : topicFilters) {
        if (!ItemMatchesTopic(item, topic)) {
          matches = false;
          break;
        }
      }
      if (matches) {
        filtered.append(item);
      }
    }
    items["items"] = filtered;
    items["total"] = static_cast<Json::UInt64>(filtered.size());
  }

  response["query"] = items;
  response["total"] = items["total"];
  response["items"] = items["items"];
  return response;
}

Json::Value BacklogWebviewService::RunSavedView(const std::string& viewId,
                                                const ItemQueryOptions& options) {
  Json::Value response(Json::objectValue);
  auto normalized = text::ToLower(Trim(viewId));
  if (normalized == "ready-approval") {
    normalized = "ready-frontier";
  } else if (normalized == "result-review") {
    normalized = "needs-review";
  } else if (normalized == "blocked") {
    normalized = "blocked-dirty";
  } else if (normalized == "stale-inprogress") {
    normalized = "stale-drift";
  } else if (normalized == "missing-evidence") {
    normalized = "evidence-gap";
  }
  const auto* selected = static_cast<const SavedViewDefinition*>(nullptr);
  for (const auto& view : SavedViews()) {
    if (view.id == normalized) {
      selected = &view;
      break;
    }
  }
  if (selected == nullptr) {
    response["error"] = "Saved view not found";
    return response;
  }

  response["view"] = SavedViewToJson(*selected);
  auto result = RunKobql(selected->kobql, options);
  if (selected->id == "evidence-gap" && !result.isMember("error")) {
    Json::Value filtered(Json::arrayValue);
    for (const auto& item : result["items"]) {
      auto detail = GetEvidenceDetail(item["product"].asString(), item["id"].asString());
      if (!detail["evidence"]["complete"].asBool()) {
        filtered.append(item);
      }
    }
    result["items"] = filtered;
    result["total"] = static_cast<Json::UInt64>(filtered.size());
  }
  response["result"] = result;
  return response;
}

Json::Value BacklogWebviewService::PreviewCommand(const std::string& phrase,
                                                  const ItemQueryOptions& options) {
  Json::Value response(Json::objectValue);
  const auto input = Trim(phrase);
  const auto lowered = text::ToLower(input);
  response["phrase"] = input;
  response["read_only"] = true;
  response["mutation_allowed"] = false;

  if (input.empty()) {
    response["error"] = "Missing command phrase";
    return response;
  }

  std::vector<std::string> stateFilters;
  if (ContentContainsAny(lowered, {"ready"})) {
    stateFilters.emplace_back("Ready");
  }
  if (ContentContainsAny(lowered, {"review"})) {
    stateFilters.emplace_back("Review");
  }
  if (ContentContainsAny(lowered, {"blocked", "blocker"})) {
    stateFilters.emplace_back("Blocked");
  }
  if (ContentContainsAny(lowered, {"in progress", "active", "running"})) {
    stateFilters.emplace_back("InProgress");
  }
  if (ContentContainsAny(lowered, {"done", "closed", "complete"})) {
    stateFilters.emplace_back("Done");
  }
  std::vector<std::string> typeFilters;
  if (ContentContainsAny(lowered, {"subtask", "subtasks", "sub-task", "sub-tasks"})) {
    typeFilters.emplace_back("SubTask");
  } else if (ContentContainsAny(lowered, {"task", "tasks"})) {
    typeFilters.emplace_back("Task");
  }
  if (ContentContainsAny(lowered, {"bug", "bugs"})) {
    typeFilters.emplace_back("Bug");
  }
  if (ContentContainsAny(lowered, {"issue", "issues", "triage"})) {
    typeFilters.emplace_back("Issue");
  }
  if (ContentContainsAny(lowered, {"feature", "features"})) {
    typeFilters.emplace_back("Feature");
  }
  if (ContentContainsAny(lowered, {"topic", "topics"})) {
    typeFilters.emplace_back("Topic");
  }

  // Ambiguous phrases naming several states or types fail closed instead of
  // silently AND-ing contradictory filters into an empty preview.
  if (stateFilters.size() > 1 || typeFilters.size() > 1) {
    const auto joinFilters = [](const std::vector<std::string>& filters) {
      std::string joined;
      for (const auto& filter : filters) {
        joined += (joined.empty() ? "" : ", ") + filter;
      }
      return joined;
    };
    response["error"] = "Ambiguous command phrase: multiple " +
                        std::string(stateFilters.size() > 1 ? "state" : "type") +
                        " filters (" +
                        joinFilters(stateFilters.size() > 1 ? stateFilters
                                                            : typeFilters) +
                        "); refine to a single value";
    return response;
  }

  std::string kobql;
  for (const auto& state : stateFilters) {
    kobql += "state:" + state + " ";
  }
  for (const auto& type : typeFilters) {
    kobql += "type:" + type + " ";
  }

  if (kobql.empty()) {
    response["error"] = "Unsupported command phrase";
    return response;
  }

  response["generated_kobql"] = Trim(kobql);
  response["preview"] = RunKobql(kobql, options);
  return response;
}

Json::Value BacklogWebviewService::BuildReviewInbox(const ItemQueryOptions& options) {
  Json::Value response(Json::objectValue);
  response["lanes"] = Json::objectValue;
  response["lane_taxonomy"] = ReviewLaneTaxonomy();
  response["lane_order"] = Json::arrayValue;
  for (const auto& lane : ReviewLaneOrder()) {
    response["lane_order"].append(lane);
  }
  const auto& lanes = ReviewLaneOrder();
  for (const auto& lane : lanes) {
    response["lanes"][lane] = Json::arrayValue;
  }
  response["read_only"] = true;

  auto items = QueryItems(options);
  if (items.isMember("error")) {
    return items;
  }

  for (const auto& item : items["items"]) {
    const auto detail = GetEvidenceDetail(item["product"].asString(), item["id"].asString());
    const auto evidence = detail["evidence"];
    const auto state = text::ToLower(item["state"].asString());
    auto bundle = MakeReviewBundle(item, evidence);
    const auto searchable = item["id"].asString() + "\n" + item["title"].asString() + "\n" +
                            item["content"].asString();

    auto appendQueue = [&](const std::string& lane,
                           const std::string& reasonCode,
                           const std::string& reason,
                           const Json::Value& sourceFields,
                           const std::string& suggestedDecision,
                           const std::string& diagnosticStatus = "deterministic",
                           const std::string& confidence = "high") {
      auto queued = MakeReviewQueueBundle(
          bundle, lane, reasonCode, reason, sourceFields, suggestedDecision,
          diagnosticStatus, confidence);
      const auto itemProduct = item["product"].asString();
      queued["review_draft"] = LoadReviewDecisionDraft(
          ProductRoot(itemProduct), itemProduct, item["id"].asString(),
          kDefaultReviewActorAlias);
      response["lanes"][lane].append(queued);
    };

    if (state == "ready") {
      appendQueue("Ready Frontier", "ready_frontier_candidate",
                  "Ready item is waiting for human approval, dispatch, or prioritization.",
                  ReviewSourceFields({"state"}), "approve_dispatch_or_defer");
    }
    if (state == "review") {
      appendQueue("Needs Review", "review_state",
                  "Item is in Review and needs a human result or evidence decision.",
                  ReviewSourceFields({"state"}), "accept_reject_or_request_evidence");
    }
    if (state == "inprogress" && evidence["signals"]["validation"].asBool()) {
      appendQueue("Done Candidate", "validation_seen_in_progress",
                  "In-progress item has validation evidence and may be ready to move to Review.",
                  ReviewSourceFields({"state", "evidence.signals.validation"}),
                  "review_for_completion");
    }
    if (state == "blocked") {
      appendQueue("Blocked/Dirty", "blocked_state",
                  "Blocked item needs a human unblock decision or cleanup follow-up.",
                  ReviewSourceFields({"state"}), "unblock_defer_or_split_followup");
    }
    if (!evidence["complete"].asBool() &&
        (state == "ready" || state == "review" || state == "done")) {
      appendQueue("Evidence Gap", "evidence_missing",
                  "Reviewable item is missing durable validation, artifact, or worklog evidence.",
                  ReviewSourceFields({"state", "evidence.complete", "evidence.missing"}),
                  "request_evidence_or_reopen_scope");
    }
    if (state == "done" && !evidence["complete"].asBool()) {
      appendQueue("False Done Suspect", "false_done_evidence_gap",
                  "Done item is missing enough evidence to trust the completed state.",
                  ReviewSourceFields({"state", "evidence.complete", "evidence.missing"}),
                  "reopen_or_accept_risk");
    }
    if (ContentContainsAny(searchable, {"stale", "drift", "outdated", "timeout", "timed out"})) {
      appendQueue("Stale/Drift", "stale_or_drift_signal",
                  "Item text signals stale state, drift, timeout, or freshness risk.",
                  ReviewSourceFields({"id", "title", "content"}), "refresh_intent_or_split_followup",
                  "keyword-signal", "medium");
    }
    if (state != "blocked" &&
        ContentContainsAny(searchable, {"dirty", "uncommitted", "git status", "worktree"})) {
      appendQueue("Blocked/Dirty", "dirty_work_signal",
                  "Item text mentions dirty or uncommitted work that needs reconciliation.",
                  ReviewSourceFields({"title", "content"}), "reconcile_worktree_before_done",
                  "keyword-signal", "medium");
    }
    if (ContentContainsAny(item["title"].asString() + "\n" + item["id"].asString(),
                           {"rejected", "needs fix"})) {
      if (state != "review") {
        appendQueue("Needs Review", "rejected_or_needs_fix",
                    "Rejected or needs-fix item requires a human correction decision.",
                    ReviewSourceFields({"id", "title"}), "decide_fix_reopen_or_drop",
                    "keyword-signal", "medium");
      }
    }
  }

  response["counts"] = Json::objectValue;
  for (const auto& lane : lanes) {
    response["counts"][lane] =
        static_cast<Json::UInt64>(response["lanes"][lane].size());
  }
  return response;
}

Json::Value BacklogWebviewService::BuildDoneCandidateDetector(
    const ItemQueryOptions& options) {
  Json::Value response(Json::objectValue);
  response["findings"] = Json::arrayValue;
  response["counts_by_reason"] = Json::objectValue;
  response["counts_by_severity"] = Json::objectValue;
  response["read_only"] = true;
  response["mutation_allowed"] = false;
  response["starts_agent"] = false;
  response["dispatches_work"] = false;
  response["advisory_only"] = true;
  response["empty_state"] =
      "No Done or near-Done items need detector attention for the current filters.";

  auto scanOptions = options;
  scanOptions.limit = 1000;
  scanOptions.offset = 0;
  auto items = QueryItems(scanOptions);
  if (items.isMember("error")) {
    return items;
  }
  while (items["offset"].asUInt64() + items["items"].size() < items["total"].asUInt64()) {
    scanOptions.offset = items["offset"].asUInt64() + items["items"].size();
    auto page = QueryItems(scanOptions);
    if (page.isMember("error")) {
      return page;
    }
    for (const auto& item : page["items"]) {
      items["items"].append(item);
    }
    items["warnings"] = MergeWarnings(items["warnings"], page["warnings"]);
    items["limit"] = page["limit"];
    items["offset"] = 0U;
  }
  response["products"] = items["products"];
  response["warnings"] = items["warnings"];
  response["requested_limit"] = static_cast<Json::UInt64>(options.limit);
  response["requested_offset"] = static_cast<Json::UInt64>(options.offset);
  response["scan_limit"] = items.get("limit", 0U);
  response["scan_offset"] = 0U;
  response["pagination_ignored_for_full_scan"] = true;
  response["query_total"] = items.get("total", 0U);
  response["scanned"] = static_cast<Json::UInt64>(items["items"].size());
  response["truncated"] = response["scanned"].asUInt64() <
                          response["query_total"].asUInt64();

  auto appendFinding = [&](const Json::Value& finding) {
    response["findings"].append(finding);
    const auto reason = finding.get("reason_code", "unknown").asString();
    const auto severity = finding.get("severity", "info").asString();
    response["counts_by_reason"][reason] = static_cast<Json::UInt64>(
        response["counts_by_reason"].get(reason, 0U).asUInt64() + 1U);
    response["counts_by_severity"][severity] = static_cast<Json::UInt64>(
        response["counts_by_severity"].get(severity, 0U).asUInt64() + 1U);
  };

  for (const auto& itemSummary : items["items"]) {
    if (itemSummary.get("source_kind", "").asString() != "Item") {
      continue;
    }
    const auto product = itemSummary.get("product", "").asString();
    const auto itemId = itemSummary.get("id", "").asString();
    auto detail = GetEvidenceDetail(product, itemId, options.forceRefresh);
    if (detail.isMember("error")) {
      response["warnings"].append(product + ": " + itemId + ": " +
                                  detail.get("error", "unknown error").asString());
      continue;
    }

    const auto item = detail["item"];
    const auto evidence = detail["evidence"];
    const auto state = text::ToLower(item.get("state", "").asString());
    const auto content = item.get("content", "").asString();
    const auto lastWorklog = LastRelevantWorklog(item);
    const auto& signals = evidence["signals"];
    const bool hasArtifact = JsonBoolAt(signals, "artifact");
    const bool hasValidation = JsonBoolAt(signals, "validation");
    const bool hasCommit = JsonBoolAt(signals, "commit");
    const bool hasWorklog = lastWorklog.get("status", "missing").asString() == "present";
    const bool hasPush = HasPushEvidence(content);
    const auto branchConvergence = BranchConvergenceEvidence(content);
    const bool hasBranchConvergence = branchConvergence.get("complete", false).asBool();
    const auto refs = AvailableEvidenceRefs(item, evidence, hasPush, hasBranchConvergence);
    const bool done = state == "done";
    const bool doneCandidate = state == "inprogress" && hasValidation;

    if (doneCandidate) {
      appendFinding(DoneDetectorFinding(
          item, evidence, "done_candidate", "info", "review_for_completion",
          "deterministic", lastWorklog, refs));
    }
    if (done && !evidence.get("complete", false).asBool()) {
      appendFinding(DoneDetectorFinding(
          item, evidence, "false_done_suspect", "warning",
          "request_evidence_or_reopen", "deterministic", lastWorklog, refs));
    }
    if (done && evidence.get("score", 0U).asUInt64() < 3U) {
      appendFinding(DoneDetectorFinding(
          item, evidence, "weak_done_evidence", "warning",
          "request_stronger_evidence", "deterministic", lastWorklog, refs));
    }
    if (done && !hasValidation) {
      appendFinding(DoneDetectorFinding(
          item, evidence, "missing_validation_evidence", "warning",
          "request_validation_evidence", "deterministic", lastWorklog, refs));
    }
    if ((done || doneCandidate) && (!hasCommit || !hasPush)) {
      appendFinding(DoneDetectorFinding(
          item, evidence, "missing_commit_or_push_evidence", "warning",
          "request_commit_and_remote_publication_evidence", "unknown", lastWorklog,
          refs));
    }
    if (done && (!hasArtifact || !hasWorklog)) {
      appendFinding(DoneDetectorFinding(
          item, evidence, "missing_artifact_or_worklog_evidence", "warning",
          "request_artifact_or_worklog_evidence", "deterministic", lastWorklog,
          refs));
    }
    if (HasStaleWorklogAfterDone(item, lastWorklog)) {
      appendFinding(DoneDetectorFinding(
          item, evidence, "stale_worklog_after_done", "info",
          "refresh_done_evidence_or_accept_risk", "deterministic", lastWorklog,
          refs));
    }
    if ((done || doneCandidate) && !hasBranchConvergence) {
      auto finding = DoneDetectorFinding(
          item, evidence, "branch_convergence_missing_or_unknown", "info",
          "request_branch_convergence_evidence_or_mark_not_applicable", "unknown",
          lastWorklog, refs);
      finding["branch_convergence_evidence"] = branchConvergence;
      appendFinding(finding);
    }
  }

  response["empty"] = response["findings"].empty();
  response["finding_count"] = static_cast<Json::UInt64>(response["findings"].size());
  return response;
}

Json::Value BacklogWebviewService::BuildEvidenceQualityView(
    const ItemQueryOptions& options) {
  Json::Value response(Json::objectValue);
  response["schema"] = "kob.evidence.quality_view.v1";
  response["rows"] = Json::arrayValue;
  response["counts_by_quality_state"] = Json::objectValue;
  response["read_only"] = true;
  response["mutation_allowed"] = false;
  response["starts_agent"] = false;
  response["dispatches_work"] = false;
  response["advisory_only"] = true;
  response["empty_state"] =
      "No evidence-quality rows need reviewer attention for the current filters.";

  auto scanOptions = options;
  scanOptions.limit = 1000;
  scanOptions.offset = 0;
  auto items = QueryItems(scanOptions);
  if (items.isMember("error")) {
    return items;
  }
  while (items["offset"].asUInt64() + items["items"].size() < items["total"].asUInt64()) {
    scanOptions.offset = items["offset"].asUInt64() + items["items"].size();
    auto page = QueryItems(scanOptions);
    if (page.isMember("error")) {
      return page;
    }
    for (const auto& item : page["items"]) {
      items["items"].append(item);
    }
    items["warnings"] = MergeWarnings(items["warnings"], page["warnings"]);
    items["limit"] = page["limit"];
    items["offset"] = 0U;
  }

  response["products"] = items["products"];
  response["warnings"] = items["warnings"];
  response["requested_limit"] = static_cast<Json::UInt64>(options.limit);
  response["requested_offset"] = static_cast<Json::UInt64>(options.offset);
  response["scan_limit"] = items.get("limit", 0U);
  response["scan_offset"] = 0U;
  response["pagination_ignored_for_full_scan"] = true;
  response["query_total"] = items.get("total", 0U);
  response["scanned"] = static_cast<Json::UInt64>(items["items"].size());
  response["truncated"] = response["scanned"].asUInt64() <
                          response["query_total"].asUInt64();

  auto appendRow = [&](const Json::Value& row) {
    response["rows"].append(row);
    const auto quality = row.get("quality_state", "unclear").asString();
    response["counts_by_quality_state"][quality] = static_cast<Json::UInt64>(
        response["counts_by_quality_state"].get(quality, 0U).asUInt64() + 1U);
  };

  for (const auto& itemSummary : items["items"]) {
    if (itemSummary.get("source_kind", "").asString() != "Item") {
      continue;
    }
    const auto product = itemSummary.get("product", "").asString();
    const auto itemId = itemSummary.get("id", "").asString();
    auto detail = GetEvidenceDetail(product, itemId, options.forceRefresh);
    if (detail.isMember("error")) {
      response["warnings"].append(product + ": " + itemId + ": " +
                                  detail.get("error", "unknown error").asString());
      continue;
    }

    const auto item = detail["item"];
    const auto evidence = detail["evidence"];
    const auto content = item.get("content", "").asString();
    const auto lastWorklog = LastRelevantWorklog(item);
    const bool hasPush = HasPushEvidence(content);
    const auto branchConvergence = BranchConvergenceEvidence(content);
    const auto refs = AvailableEvidenceRefs(
        item, evidence, hasPush, branchConvergence.get("complete", false).asBool());
    appendRow(EvidenceQualityRow(item, evidence, lastWorklog, refs, branchConvergence));
  }

  response["empty"] = response["rows"].empty();
  response["row_count"] = static_cast<Json::UInt64>(response["rows"].size());
  return response;
}

Json::Value BacklogWebviewService::BuildHandoffReadinessInspector(
    const ItemQueryOptions& options) {
  Json::Value response(Json::objectValue);
  response["schema"] = "kob.backboard.handoff_readiness_inspector.v1";
  response["rows"] = Json::arrayValue;
  response["diagnostics"] = Json::arrayValue;
  response["status_counts"] = Json::objectValue;
  response["blocker_counts"] = Json::objectValue;
  response["read_only"] = true;
  response["mutation_allowed"] = false;
  response["starts_agent"] = false;
  response["dispatches_work"] = false;
  response["creates_work_order_prompt"] = false;
  response["advisory_only"] = true;
  response["dispatch_boundary"] =
      "KOA and Ark Console remain responsible for dispatch and admission.";
  response["empty_state"] =
      "No Ready or explicitly selected handoff candidates match the current filters.";

  auto scanOptions = options;
  scanOptions.limit = 1000;
  scanOptions.offset = 0;
  auto items = QueryItems(scanOptions);
  if (items.isMember("error")) {
    return items;
  }
  while (items["offset"].asUInt64() + items["items"].size() < items["total"].asUInt64()) {
    scanOptions.offset = items["offset"].asUInt64() + items["items"].size();
    auto page = QueryItems(scanOptions);
    if (page.isMember("error")) {
      return page;
    }
    for (const auto& item : page["items"]) {
      items["items"].append(item);
    }
    items["warnings"] = MergeWarnings(items["warnings"], page["warnings"]);
    items["limit"] = page["limit"];
    items["offset"] = 0U;
  }

  response["products"] = items["products"];
  response["warnings"] = items["warnings"];
  response["requested_limit"] = static_cast<Json::UInt64>(options.limit);
  response["requested_offset"] = static_cast<Json::UInt64>(options.offset);
  response["scan_limit"] = items.get("limit", 0U);
  response["scan_offset"] = 0U;
  response["pagination_ignored_for_full_scan"] = true;
  response["query_total"] = items.get("total", 0U);
  response["scanned"] = static_cast<Json::UInt64>(items["items"].size());
  response["truncated"] = response["scanned"].asUInt64() <
                          response["query_total"].asUInt64();

  const bool explicitTextSelection = !Trim(options.text).empty();
  for (const auto& itemSummary : items["items"]) {
    if (itemSummary.get("source_kind", "").asString() != "Item") {
      continue;
    }
    const auto state = text::ToLower(itemSummary.get("state", "").asString());
    if (state != "ready" && !explicitTextSelection) {
      continue;
    }

    const auto product = itemSummary.get("product", "").asString();
    const auto itemId = itemSummary.get("id", "").asString();
    auto detail = GetItem(product, itemId, options.forceRefresh);
    if (detail.isMember("error")) {
      response["warnings"].append(product + ": " + itemId + ": " +
                                  detail.get("error", "unknown error").asString());
      continue;
    }

    auto row = BuildHandoffReadinessRow(detail["item"]);
    response["rows"].append(row);
    const auto status = row.get("status", "unknown").asString();
    response["status_counts"][status] = static_cast<Json::UInt64>(
        response["status_counts"].get(status, 0U).asUInt64() + 1U);
    for (const auto& blocker : row["blockers"]) {
      const auto code = blocker.get("code", "unknown").asString();
      response["blocker_counts"][code] = static_cast<Json::UInt64>(
          response["blocker_counts"].get(code, 0U).asUInt64() + 1U);
    }
    for (const auto& diagnostic : row["diagnostics"]) {
      response["diagnostics"].append(diagnostic);
    }
  }

  response["empty"] = response["rows"].empty();
  response["row_count"] = static_cast<Json::UInt64>(response["rows"].size());
  response["safe_candidate_count"] =
      response["status_counts"].get("safe_candidate", 0U);
  response["blocked_count"] = response["status_counts"].get("blocked", 0U);
  response["gap_count"] = static_cast<Json::UInt64>(response["diagnostics"].size());
  for (const auto& row : response["rows"]) {
    response["gap_count"] = static_cast<Json::UInt64>(
        response["gap_count"].asUInt64() + row.get("gap_count", 0U).asUInt64());
  }
  return response;
}

Json::Value BacklogWebviewService::BuildContextRecoverySummary(
    const std::string& area,
    const ItemQueryOptions& options) {
  Json::Value response(Json::objectValue);
  response["schema"] = "kob.context.recovery_summary.v1";
  response["area"] = area.empty() ? "Backboard context recovery" : area;
  response["read_only"] = true;
  response["mutation_allowed"] = false;
  response["starts_agent"] = false;
  response["dispatches_work"] = false;
  response["advisory_only"] = true;

  auto scanOptions = options;
  scanOptions.limit = 1000;
  scanOptions.offset = 0;
  auto items = QueryItems(scanOptions);
  if (items.isMember("error")) {
    return items;
  }
  while (items["offset"].asUInt64() + items["items"].size() < items["total"].asUInt64()) {
    scanOptions.offset = items["offset"].asUInt64() + items["items"].size();
    auto page = QueryItems(scanOptions);
    if (page.isMember("error")) {
      return page;
    }
    for (const auto& item : page["items"]) {
      items["items"].append(item);
    }
    items["warnings"] = MergeWarnings(items["warnings"], page["warnings"]);
    items["limit"] = page["limit"];
    items["offset"] = 0U;
  }

  Json::Value allRefs(Json::arrayValue);
  Json::Value activeRefs(Json::arrayValue);
  Json::Value riskRefs(Json::arrayValue);
  Json::Value evidenceRefs(Json::arrayValue);
  Json::Value nextRefs(Json::arrayValue);
  Json::Value decisionRefs(Json::arrayValue);
  Json::Value doNotRefs(Json::arrayValue);
  Json::Value counts(Json::objectValue);
  Json::Value stateCounts(Json::objectValue);
  Json::Value typeCounts(Json::objectValue);
  size_t evidenceSignals = 0;
  size_t staleSignals = 0;
  size_t riskSignals = 0;

  for (const auto& itemSummary : items["items"]) {
    if (itemSummary.get("source_kind", "").asString() != "Item") {
      continue;
    }
    const auto product = itemSummary.get("product", "").asString();
    const auto itemId = itemSummary.get("id", "").asString();
    auto detail = GetEvidenceDetail(product, itemId, options.forceRefresh);
    if (detail.isMember("error")) {
      items["warnings"].append(product + ": " + itemId + ": " +
                               detail.get("error", "unknown error").asString());
      continue;
    }
    const auto item = detail["item"];
    const auto evidence = detail["evidence"];
    const auto ref = ContextRef(item);
    allRefs.append(ref);

    const auto state = text::ToLower(item.get("state", "").asString());
    const auto type = item.get("type", "unknown").asString();
    stateCounts[state.empty() ? "unknown" : state] = static_cast<Json::UInt64>(
        stateCounts.get(state.empty() ? "unknown" : state, 0U).asUInt64() + 1U);
    typeCounts[type] = static_cast<Json::UInt64>(typeCounts.get(type, 0U).asUInt64() + 1U);

    if (state == "inprogress" || state == "review" || state == "blocked") {
      activeRefs.append(ref);
    }
    if (state == "ready" || state == "inprogress" || state == "review") {
      nextRefs.append(ref);
    }
    const auto content = item.get("content", "").asString();
    if (ContentContainsAny(content, {"risk", "blocked", "blocker", "unsafe", "do not", "stale", "drift", "outdated"})) {
      riskRefs.append(ref);
      ++riskSignals;
    }
    if (ContentContainsAny(content, {"do not", "non-goal", "unsafe", "unrelated", "private", "secret"})) {
      doNotRefs.append(ref);
    }
    if (JsonBoolAt(evidence["signals"], "validation") || JsonBoolAt(evidence["signals"], "artifact") ||
        JsonBoolAt(evidence["signals"], "commit")) {
      evidenceRefs.append(ref);
      ++evidenceSignals;
    }
    const auto lastWorklog = LastRelevantWorklog(item);
    if (HasStaleWorklogAfterDone(item, lastWorklog) ||
        ContentContainsAny(content, {"stale", "drift", "outdated", "timed out"})) {
      ++staleSignals;
    }
    if (type == "Decision" || type == "ADR" || !item["decisions"].empty()) {
      decisionRefs.append(ref);
    }
  }

  counts["items"] = static_cast<Json::UInt64>(allRefs.size());
  counts["evidence_signals"] = static_cast<Json::UInt64>(evidenceSignals);
  counts["risk_signals"] = static_cast<Json::UInt64>(riskSignals);
  counts["stale_signals"] = static_cast<Json::UInt64>(staleSignals);
  counts["states"] = stateCounts;
  counts["types"] = typeCounts;
  response["counts"] = counts;
  response["products"] = items["products"];
  response["warnings"] = items["warnings"];
  response["requested_limit"] = static_cast<Json::UInt64>(options.limit);
  response["requested_offset"] = static_cast<Json::UInt64>(options.offset);
  response["scan_limit"] = items.get("limit", 0U);
  response["scan_offset"] = 0U;
  response["pagination_ignored_for_full_scan"] = true;
  response["query_total"] = items.get("total", 0U);
  response["scanned"] = static_cast<Json::UInt64>(items["items"].size());
  response["truncated"] = response["scanned"].asUInt64() <
                          response["query_total"].asUInt64();

  const auto itemCount = allRefs.size();
  response["area_summary"] = ContextSection(
      response["area"].asString() + " covers " + std::to_string(itemCount) +
          " selected backlog item records for recovery.",
      FirstRefs(allRefs, 5), itemCount == 0 ? "missing" : "weak",
      {"Summary is derived from selected backlog records, not generated from private context."});
  response["current_state"] = ContextSection(
      "Current state is represented by selected item state/type counts.",
      FirstRefs(activeRefs.empty() ? allRefs : activeRefs, 5),
      itemCount == 0 ? "missing" : "weak",
      {"Use raw item refs for authoritative status before acting."});
  response["key_decisions"] = ContextSection(
      decisionRefs.empty()
          ? "No explicit decision or ADR records were found in the selected set."
          : "Decision-shaped records are available in the selected set.",
      FirstRefs(decisionRefs, 5), decisionRefs.empty() ? "missing" : "weak",
      {"Unsupported decision history is labeled missing instead of inferred."});
  response["active_risks"] = ContextSection(
      riskRefs.empty()
          ? "No deterministic blocker, stale, drift, or unsafe-boundary terms were found."
          : "Risk, blocker, stale, drift, or unsafe-boundary terms were found in selected records.",
      FirstRefs(riskRefs, 5), riskRefs.empty() ? "unclear" : "weak",
      {"Keyword risk signals require human review."});
  response["evidence"] = ContextSection(
      evidenceSignals == 0
          ? "No durable validation, artifact, or commit evidence signals were found."
          : "Validation, artifact, or commit evidence signals were found in selected records.",
      FirstRefs(evidenceRefs, 5), evidenceSignals == 0 ? "missing" : "weak",
      {"Evidence summaries are deterministic heuristics and must link back to raw records."});
  response["next_actions"] = ContextSection(
      nextRefs.empty()
          ? "No Ready, InProgress, or Review records were found for immediate handoff."
          : "Review Ready, InProgress, and Review records before starting or continuing work.",
      FirstRefs(nextRefs, 5), nextRefs.empty() ? "unclear" : "weak",
      {"This lens does not start agents or approve execution."});
  response["do_not_touch"] = ContextSection(
      "Do not mutate backlog state, expose private paths or secrets, or treat unsupported summaries as source records.",
      FirstRefs(doNotRefs, 5), "strong",
      {"Ark Console execution approval remains separate.",
       "Use raw refs before touching unrelated dirty work."});
  return response;
}

Json::Value BacklogWebviewService::BuildProductMapNavigation(
    const ItemQueryOptions& options) {
  Json::Value response(Json::objectValue);
  response["schema"] = "kob.backboard.product_map_navigation.v1";
  response["read_only"] = true;
  response["mutation_allowed"] = false;
  response["starts_agent"] = false;
  response["dispatches_work"] = false;
  response["nodes"] = Json::arrayValue;
  response["edges"] = Json::arrayValue;
  response["diagnostics"] = Json::arrayValue;

  auto items = QueryItems(options);
  if (items.isMember("error")) {
    response["error"] = items["error"];
    return response;
  }

  std::set<std::string> nodeIds;
  std::set<std::string> edgeKeys;
  std::map<std::string, Json::Value> itemByKey;
  std::map<std::string, Json::Value> adrByKey;
  std::map<std::string, std::string> nodeIdByKey;
  std::map<std::string, std::string> topicNodeByTitle;

  auto appendNode = [&](const Json::Value& node) {
    const auto id = node.get("id", "").asString();
    if (!id.empty() && nodeIds.insert(id).second) {
      response["nodes"].append(node);
    }
  };

  auto appendEdge = [&](const Json::Value& edge) {
    const auto key = edge.get("from", "").asString() + "\n" +
                     edge.get("to", "").asString() + "\n" +
                     edge.get("edge_type", "").asString();
    if (edgeKeys.insert(key).second) {
      response["edges"].append(edge);
    }
  };

  auto appendDiagnostic = [&](const Json::Value& diagnostic) {
    response["diagnostics"].append(diagnostic);
  };

  for (const auto& item : items["items"]) {
    const auto id = item.get("id", "").asString();
    const auto product = item.get("product", "").asString();
    const auto type = item.get("type", "").asString();
    if (id.empty() || product.empty()) {
      continue;
    }
    const auto key = ProductItemKey(product, id);
    itemByKey[key] = item;
    if (type == "ADR") {
      adrByKey[key] = item;
    }
    const auto nodeType = ProductMapNodeTypeForItemType(type);
    if (!nodeType.has_value()) {
      continue;
    }
    const auto nodeId = ProductMapNodeId(*nodeType, id);
    nodeIdByKey[key] = nodeId;
    appendNode(ProductMapNode(item, *nodeType));
    if (*nodeType == "topic") {
      topicNodeByTitle[item.get("title", id).asString()] = nodeId;
    }
  }

  for (const auto& [key, item] : itemByKey) {
    const auto nodeIdIt = nodeIdByKey.find(key);
    if (nodeIdIt == nodeIdByKey.end()) {
      continue;
    }
    const auto product = item.get("product", "").asString();
    const auto id = item.get("id", "").asString();
    const auto parent = item.get("parent", "").asString();
    if (!parent.empty()) {
      const auto parentKey = ProductItemKey(product, parent);
      const auto parentNodeIt = nodeIdByKey.find(parentKey);
      if (parentNodeIt != nodeIdByKey.end()) {
        appendEdge(ProductMapEdge(parentNodeIt->second, nodeIdIt->second,
                                  "contains", MakeLogicalRef(product, parent)));
      }
    }
    for (const auto& topicValue : SplitCsv(item.get("topic", "").asString())) {
      const auto topicIt = topicNodeByTitle.find(topicValue);
      if (topicIt != topicNodeByTitle.end()) {
        appendEdge(ProductMapEdge(topicIt->second, nodeIdIt->second,
                                  "contextualizes",
                                  MakeLogicalRef(product, "", "", "", topicValue)));
      }
    }
  }

  for (const auto& [adrKey, adr] : adrByKey) {
    const auto adrId = adr.get("id", "").asString();
    const auto adrProduct = adr.get("product", "").asString();
    const auto adrNodeId = ProductMapNodeId("adr", adrId);
    const auto adrRef = MakeLogicalRef(adrProduct, "", adrId);

    if (adr["feature_refs"].empty()) {
      appendDiagnostic(ProductMapDiagnostic(
          "missing_ref", adrNodeId,
          "ADR lifecycle metadata has no impacted feature or follow-up work refs.",
          {adrRef}));
    }
    for (const auto& featureRef : adr["feature_refs"]) {
      const auto [featureProduct, featureId] =
          SplitReferenceProduct(featureRef.asString(), adrProduct);
      if (featureId.empty()) {
        continue;
      }
      const auto featureKey = ProductItemKey(featureProduct, featureId);
      const auto featureIt = itemByKey.find(featureKey);
      const auto featureNodeIt = nodeIdByKey.find(featureKey);
      if (featureIt == itemByKey.end() || featureNodeIt == nodeIdByKey.end()) {
        appendDiagnostic(ProductMapDiagnostic(
            "missing_ref", ProductMapNodeId("feature", featureId),
            "ADR references a feature or work item that is not present in the selected Product Map scope.",
            {adrRef}));
        continue;
      }

      const auto featureNodeId = featureNodeIt->second;
      appendEdge(ProductMapEdge(
          featureNodeId, adrNodeId, "decided_by",
          MakeLogicalRef(featureProduct, featureId)));
      appendEdge(ProductMapEdge(
          adrNodeId, featureNodeId, "impacts_feature", adrRef));
      if (featureIt->second.get("type", "").asString() != "Feature") {
        appendEdge(ProductMapEdge(
            adrNodeId, featureNodeId, "follow_up_work", adrRef));
      }
    }

    if (adr["evidence_refs"].empty()) {
      appendDiagnostic(ProductMapDiagnostic(
          "evidence_gap", adrNodeId,
          "ADR lifecycle metadata has no evidence refs; Backboard should show this as a review gap, not infer support."));
    }
    for (const auto& evidenceRef : adr["evidence_refs"]) {
      const auto [evidenceProduct, evidenceId] =
          SplitReferenceProduct(evidenceRef.asString(), adrProduct);
      if (evidenceId.empty()) {
        continue;
      }
      const auto evidenceKey = ProductItemKey(evidenceProduct, evidenceId);
      const auto evidenceIt = itemByKey.find(evidenceKey);
      if (evidenceIt == itemByKey.end()) {
        appendDiagnostic(ProductMapDiagnostic(
            "missing_ref", ProductMapNodeId("evidence", evidenceId),
            "ADR evidence ref is not present in the selected Product Map scope.",
            {adrRef}));
        continue;
      }
      const auto evidenceNodeId = ProductMapNodeId("evidence", evidenceId);
      appendNode(ProductMapEvidenceNode(
          evidenceProduct, evidenceId,
          evidenceIt->second.get("title", evidenceId).asString()));
      appendEdge(ProductMapEdge(
          adrNodeId, evidenceNodeId, "supported_by", adrRef));

      for (const auto& featureRef : adr["feature_refs"]) {
        const auto [featureProduct, featureId] =
            SplitReferenceProduct(featureRef.asString(), adrProduct);
        const auto featureNodeIt =
            nodeIdByKey.find(ProductItemKey(featureProduct, featureId));
        if (featureNodeIt != nodeIdByKey.end()) {
          appendEdge(ProductMapEdge(
              featureNodeIt->second, evidenceNodeId, "has_evidence",
              MakeLogicalRef(featureProduct, featureId)));
        }
      }
    }

    for (const auto& supersededBy : adr["superseded_by"]) {
      const auto [targetProduct, targetAdrId] =
          SplitReferenceProduct(supersededBy.asString(), adrProduct);
      if (!targetAdrId.empty()) {
        const auto targetAdrKey = ProductItemKey(targetProduct, targetAdrId);
        if (adrByKey.find(targetAdrKey) != adrByKey.end()) {
          appendEdge(ProductMapEdge(
              adrNodeId, ProductMapNodeId("adr", targetAdrId), "superseded_by",
              adrRef));
        } else {
          appendDiagnostic(ProductMapDiagnostic(
              "missing_ref", ProductMapNodeId("adr", targetAdrId),
              "ADR supersession ref is not present in the selected Product Map scope.",
              {adrRef}));
        }
      }
    }

    const auto decisionStatus =
        text::ToLower(adr.get("decision_status", "").asString());
    if (decisionStatus == "stale" || decisionStatus == "revisit_needed") {
      appendDiagnostic(ProductMapDiagnostic(
          "stale_ref", adrNodeId,
          "ADR lifecycle status requires review before trusting this Product Map link.",
          {adrRef}));
    }
  }

  response["node_count"] = static_cast<Json::UInt64>(response["nodes"].size());
  response["edge_count"] = static_cast<Json::UInt64>(response["edges"].size());
  response["diagnostic_count"] = static_cast<Json::UInt64>(response["diagnostics"].size());
  response["products"] = items["products"];
  response["warnings"] = items["warnings"];
  return response;
}

Json::Value BacklogWebviewService::BuildFeatureEvolutionTimeline(
    const ItemQueryOptions& options,
    const std::string& product,
    const std::string& featureId) {
  Json::Value response(Json::objectValue);
  response["schema"] = "kob.backboard.feature_evolution_timeline.v1";
  response["view"] = "Feature Evolution";
  response["read_only"] = true;
  response["mutation_allowed"] = false;
  response["starts_agent"] = false;
  response["dispatches_work"] = false;
  response["canvas_mode"] = false;
  response["advisory_only"] = true;
  response["empty_state"] =
      "No Feature Evolution events were found for the selected scope.";
  response["events"] = Json::arrayValue;
  response["relationships"] = Json::arrayValue;
  response["diagnostics"] = Json::arrayValue;
  response["warnings"] = Json::arrayValue;

  std::vector<std::string> selectedProducts;
  if (!product.empty() && product != "all") {
    selectedProducts.push_back(product);
  } else {
    selectedProducts = ResolveSelectedProducts(options.products);
  }
  response["products"] = Json::arrayValue;
  for (const auto& selectedProduct : selectedProducts) {
    response["products"].append(selectedProduct);
  }
  if (!product.empty() && product != "all" && !featureId.empty()) {
    response["feature_ref"] = MakeLogicalRef(product, featureId);
  }
  if (selectedProducts.empty()) {
    response["empty"] = true;
    return response;
  }

  std::vector<Json::Value> eventRows;
  std::set<std::string> eventIds;

  auto appendDiagnostic = [&](const Json::Value& diagnostic) {
    AppendUniqueJson(response["diagnostics"], diagnostic);
  };

  auto appendEventDiagnostic = [&](Json::Value& event,
                                   const Json::Value& diagnostic) {
    AppendUniqueJson(event["diagnostics"], diagnostic);
    appendDiagnostic(diagnostic);
  };

  auto appendRefs = [](Json::Value& target,
                       const Json::Value& rawRefs,
                       const std::string& fallbackProduct) {
    if (!rawRefs.isArray()) {
      return;
    }
    for (const auto& rawRef : rawRefs) {
      auto ref = FeatureEvolutionLogicalRef(rawRef, fallbackProduct);
      if (!FeatureEvolutionRefId(ref).empty()) {
        AppendUniqueJson(target, ref);
      }
    }
  };

  auto appendEvent = [&](const Json::Value& rawEvent,
                         const std::string& sourceProduct,
                         const std::string& sourceId) {
    if (!rawEvent.isObject()) {
      return;
    }
    const auto eventId = rawEvent.get("event_id", "").asString();
    if (eventId.empty()) {
      appendDiagnostic(FeatureEvolutionDiagnostic(
          "event_schema_gap", FeatureEvolutionTarget(sourceProduct, sourceId),
          "Feature Evolution event is missing event_id."));
      return;
    }
    const auto featureRef =
        FeatureEvolutionLogicalRef(rawEvent["feature_ref"], sourceProduct);
    if (!featureId.empty() &&
        !FeatureEvolutionRefMatchesFeature(featureRef, sourceProduct, product,
                                           featureId)) {
      return;
    }
    const auto eventProduct = featureRef.get("product", sourceProduct).asString();
    Json::Value row(Json::objectValue);
    row["event_id"] = eventId;
    row["event_ref"] = FeatureEvolutionEventRef(eventProduct, eventId);
    row["event_type"] = rawEvent.get("event_type", "unknown").asString();
    row["occurred_at"] = rawEvent.get("occurred_at", "").asString();
    row["summary"] = rawEvent.get("summary", "").asString();
    row["source_id"] = sourceId;
    row["affected_feature_ref"] = featureRef;
    row["source_refs"] = Json::arrayValue;
    row["evidence_refs"] = Json::arrayValue;
    row["relationships"] = Json::arrayValue;
    row["diagnostics"] = Json::arrayValue;
    appendRefs(row["source_refs"], rawEvent["source_refs"], eventProduct);
    appendRefs(row["evidence_refs"], rawEvent["evidence_refs"], eventProduct);

    if (!FeatureEvolutionEventTypes().count(row["event_type"].asString())) {
      appendEventDiagnostic(row, FeatureEvolutionDiagnostic(
          "unsupported_event_type", FeatureEvolutionTarget(eventProduct, eventId),
          "Feature Evolution event type is not in the supported timeline taxonomy.",
          row["event_ref"]));
    }
    if (FeatureEvolutionRefId(featureRef).empty()) {
      appendEventDiagnostic(row, FeatureEvolutionDiagnostic(
          "missing_ref", FeatureEvolutionTarget(eventProduct, eventId),
          "Feature Evolution event is missing an affected feature ref.",
          row["event_ref"]));
    }
    if (row["source_refs"].empty() && row["evidence_refs"].empty()) {
      appendEventDiagnostic(row, FeatureEvolutionDiagnostic(
          "evidence_gap", FeatureEvolutionTarget(eventProduct, eventId),
          "Feature Evolution event has no source or evidence refs.",
          row["event_ref"]));
    }
    if (rawEvent["diagnostics"].isArray()) {
      for (const auto& diagnostic : rawEvent["diagnostics"]) {
        appendEventDiagnostic(row, FeatureEvolutionDiagnostic(
            "event_note", FeatureEvolutionTarget(eventProduct, eventId),
            diagnostic.asString(), row["event_ref"]));
      }
    }

    eventIds.insert(eventId);
    eventRows.push_back(row);
  };

  for (const auto& selectedProduct : selectedProducts) {
    const auto productRoot = ProductRoot(selectedProduct);
    for (const auto& path : FeatureEvolutionEventCandidateFiles(productRoot)) {
      Json::Value source(Json::objectValue);
      const auto sourceId = FeatureEvolutionSourceId(path);
      if (!ReadJsonFile(path, source) || !source.isObject()) {
        appendDiagnostic(FeatureEvolutionDiagnostic(
            "event_source_parse_failed",
            FeatureEvolutionTarget(selectedProduct, sourceId),
            "Feature Evolution JSON source could not be parsed."));
        continue;
      }
      const auto sourceProduct =
          source.get("product", selectedProduct).asString().empty()
              ? selectedProduct
              : source.get("product", selectedProduct).asString();
      if (source["events"].isArray()) {
        for (const auto& event : source["events"]) {
          appendEvent(event, sourceProduct, sourceId);
        }
      } else if (source.isMember("event_id")) {
        appendEvent(source, sourceProduct, sourceId);
      } else {
        appendDiagnostic(FeatureEvolutionDiagnostic(
            "event_source_schema_gap",
            FeatureEvolutionTarget(sourceProduct, sourceId),
            "Feature Evolution source is missing an event object or events array."));
      }
    }
  }

  std::sort(eventRows.begin(), eventRows.end(),
            [](const Json::Value& lhs, const Json::Value& rhs) {
              return std::tuple<std::string, std::string>(
                         lhs.get("occurred_at", "").asString(),
                         lhs.get("event_id", "").asString()) <
                     std::tuple<std::string, std::string>(
                         rhs.get("occurred_at", "").asString(),
                         rhs.get("event_id", "").asString());
            });

  const auto aliases = FeatureEvolutionNodeAliases(product, featureId, eventIds);
  for (const auto& selectedProduct : selectedProducts) {
    const auto productRoot = ProductRoot(selectedProduct);
    for (const auto& path : DesignHistoryGraphCandidateFiles(productRoot)) {
      Json::Value graph(Json::objectValue);
      const auto sourceId = FeatureEvolutionSourceId(path);
      if (!ReadJsonFile(path, graph) || !graph.isObject()) {
        appendDiagnostic(FeatureEvolutionDiagnostic(
            "design_history_parse_failed",
            FeatureEvolutionTarget(selectedProduct, sourceId),
            "Design-history graph JSON source could not be parsed."));
        continue;
      }
      const auto sourceProduct =
          graph.get("product", selectedProduct).asString().empty()
              ? selectedProduct
              : graph.get("product", selectedProduct).asString();
      if (!graph["edges"].isArray()) {
        appendDiagnostic(FeatureEvolutionDiagnostic(
            "design_history_schema_gap",
            FeatureEvolutionTarget(sourceProduct, sourceId),
            "Design-history graph source is missing an edges array."));
        continue;
      }
      if (graph["diagnostics"].isArray()) {
        for (const auto& diagnostic : graph["diagnostics"]) {
          appendDiagnostic(FeatureEvolutionDiagnostic(
              "design_history_note", FeatureEvolutionTarget(sourceProduct, sourceId),
              diagnostic.asString()));
        }
      }
      for (const auto& rawEdge : graph["edges"]) {
        if (!rawEdge.isObject()) {
          continue;
        }
        const auto edgeType = rawEdge.get("edge_type", "").asString();
        if (!FeatureEvolutionRelationshipTypes().count(edgeType)) {
          appendDiagnostic(FeatureEvolutionDiagnostic(
              "unsupported_relationship",
              FeatureEvolutionTarget(sourceProduct, sourceId),
              "Design-history edge type is not supported by Feature Evolution timeline."));
          continue;
        }
        if (!FeatureEvolutionRelationTouchesAliases(rawEdge, aliases)) {
          continue;
        }
        Json::Value relationship(Json::objectValue);
        relationship["edge_type"] = edgeType;
        relationship["from"] = rawEdge.get("from", "").asString();
        relationship["to"] = rawEdge.get("to", "").asString();
        relationship["source_id"] = sourceId;
        relationship["render_hint"] = rawEdge.get("render_hint", "").asString();
        relationship["source_ref"] =
            FeatureEvolutionLogicalRef(rawEdge["source_ref"], sourceProduct);
        AppendUniqueJson(response["relationships"], relationship);
      }
    }
  }

  for (Json::ArrayIndex relationshipIndex = 0;
       relationshipIndex < response["relationships"].size();
       ++relationshipIndex) {
    const auto& relationship = response["relationships"][relationshipIndex];
    for (auto& event : eventRows) {
      if (FeatureEvolutionRelationTouchesEvent(relationship,
                                               event["event_id"].asString())) {
        AppendUniqueJson(event["relationships"], relationship);
      }
    }
  }

  for (Json::ArrayIndex index = 0; index < eventRows.size(); ++index) {
    eventRows[index]["ordering"] = index + 1U;
    response["events"].append(eventRows[index]);
  }
  if (!featureId.empty() && response["events"].empty()) {
    appendDiagnostic(FeatureEvolutionDiagnostic(
        "missing_history", FeatureEvolutionTarget(product, featureId),
        "No Feature Evolution events were found for this feature; Backboard leaves the history as an explicit gap.",
        MakeLogicalRef(product, featureId)));
  }

  response["event_count"] = static_cast<Json::UInt64>(response["events"].size());
  response["relationship_count"] =
      static_cast<Json::UInt64>(response["relationships"].size());
  response["diagnostic_count"] =
      static_cast<Json::UInt64>(response["diagnostics"].size());
  response["empty"] = response["events"].empty();
  return response;
}

Json::Value BacklogWebviewService::BuildVersionGoalLedger(
    const ItemQueryOptions& options) {
  Json::Value response(Json::objectValue);
  response["schema"] = "kob.backboard.version_goal_ledger_projection.v1";
  response["view"] = "Version Goal Ledger";
  response["read_only"] = true;
  response["mutation_allowed"] = false;
  response["starts_agent"] = false;
  response["dispatches_work"] = false;
  response["advisory_only"] = true;
  response["filters_ignored_for_ref_resolution"] = true;
  response["empty_state"] =
      "No Version Goal Ledger records were found for the selected product scope.";
  response["goals"] = Json::arrayValue;
  response["diagnostics"] = Json::arrayValue;
  response["warnings"] = Json::arrayValue;
  response["status_counts"] = Json::objectValue;
  response["slice_order"] = Json::arrayValue;
  response["slices"] = Json::objectValue;
  for (const auto& status : VersionGoalStatuses()) {
    response["status_counts"][status] = 0U;
  }
  for (const auto& slice : {"current", "next", "future"}) {
    response["slice_order"].append(slice);
    response["slices"][slice] = Json::arrayValue;
  }

  const auto selectedProducts = ResolveSelectedProducts(options.products);
  response["products"] = Json::arrayValue;
  for (const auto& product : selectedProducts) {
    response["products"].append(product);
  }
  if (selectedProducts.empty()) {
    response["empty"] = true;
    return response;
  }

  ItemQueryOptions scanOptions;
  scanOptions.products = selectedProducts;
  scanOptions.limit = 1000;
  scanOptions.offset = 0;
  scanOptions.forceRefresh = options.forceRefresh;
  auto items = QueryItems(scanOptions);
  if (items.isMember("error")) {
    response["error"] = items["error"];
    response["error_code"] = items.get("error_code", "roadmap.items_failed");
    return response;
  }
  while (items["offset"].asUInt64() + items["items"].size() <
         items["total"].asUInt64()) {
    scanOptions.offset = items["offset"].asUInt64() + items["items"].size();
    auto page = QueryItems(scanOptions);
    if (page.isMember("error")) {
      response["error"] = page["error"];
      response["error_code"] = page.get("error_code", "roadmap.items_failed");
      return response;
    }
    for (const auto& item : page["items"]) {
      items["items"].append(item);
    }
    items["warnings"] = MergeWarnings(items["warnings"], page["warnings"]);
    items["limit"] = page["limit"];
    items["offset"] = 0U;
  }
  response["warnings"] = items["warnings"];
  response["query_total"] = items.get("total", 0U);
  response["scanned_items"] = static_cast<Json::UInt64>(items["items"].size());

  std::map<std::string, Json::Value> itemByKey;
  std::map<std::string, std::string> keyByUid;
  for (const auto& item : items["items"]) {
    const auto product = item.get("product", "").asString();
    const auto id = item.get("id", "").asString();
    if (product.empty() || id.empty()) {
      continue;
    }
    const auto key = ProductItemKey(product, id);
    itemByKey[key] = item;
    const auto uid = item.get("uid", "").asString();
    if (!uid.empty()) {
      keyByUid[ProductItemKey(product, uid)] = key;
    }
  }

  std::vector<VersionGoalLedgerSource> sources;
  for (const auto& product : selectedProducts) {
    const auto productRoot = ProductRoot(product);
    for (const auto& path : VersionGoalLedgerCandidateFiles(productRoot)) {
      Json::Value ledger(Json::objectValue);
      const auto sourceId = VersionGoalSourceId(path);
      if (!ReadJsonFile(path, ledger) || !ledger.isObject()) {
        response["diagnostics"].append(VersionGoalDiagnostic(
            "ledger_parse_failed", "", product + ":" + sourceId,
            "Version Goal Ledger JSON could not be parsed."));
        continue;
      }
      if (ledger.get("schema", "").asString() !=
              "kob.roadmap.version_goal_ledger.v1" ||
          !ledger["goals"].isArray()) {
        response["diagnostics"].append(VersionGoalDiagnostic(
            "ledger_schema_gap", "", product + ":" + sourceId,
            "Version Goal Ledger source is missing the expected schema marker or goals array."));
        continue;
      }
      VersionGoalLedgerSource source;
      source.product = ledger.get("product", product).asString().empty()
          ? product
          : ledger.get("product", product).asString();
      source.targetVersion = ledger.get("target_version", "unknown").asString();
      source.sourceId = sourceId;
      source.ledger = ledger;
      sources.push_back(source);
    }
  }

  std::sort(sources.begin(), sources.end(),
            [](const VersionGoalLedgerSource& lhs,
               const VersionGoalLedgerSource& rhs) {
              return std::tie(lhs.product, lhs.targetVersion, lhs.sourceId) <
                     std::tie(rhs.product, rhs.targetVersion, rhs.sourceId);
            });

  std::map<std::string, size_t> targetIndex;
  for (const auto& source : sources) {
    if (targetIndex.find(source.targetVersion) == targetIndex.end()) {
      targetIndex[source.targetVersion] = targetIndex.size();
    }
  }

  auto appendGoalDiagnostic = [&](Json::Value& goal,
                                  const Json::Value& diagnostic) {
    goal["diagnostics"].append(diagnostic);
    response["diagnostics"].append(diagnostic);
  };

  std::map<std::string, Json::Value> detailByKey;
  auto evidenceDetailFor = [&](const Json::Value& item) -> Json::Value {
    const auto product = item.get("product", "").asString();
    const auto id = item.get("id", "").asString();
    const auto key = ProductItemKey(product, id);
    const auto cached = detailByKey.find(key);
    if (cached != detailByKey.end()) {
      return cached->second;
    }
    auto detail = GetEvidenceDetail(product, id, options.forceRefresh);
    detailByKey[key] = detail;
    return detail;
  };

  for (const auto& source : sources) {
    const auto slice = VersionGoalSliceForTarget(
        source.targetVersion, targetIndex[source.targetVersion]);
    for (const auto& rawGoal : source.ledger["goals"]) {
      if (!rawGoal.isObject()) {
        continue;
      }
      Json::Value goal(Json::objectValue);
      const auto goalId = rawGoal.get("goal_id", "").asString();
      goal["goal_id"] = goalId;
      goal["summary"] = rawGoal.get("summary", goalId).asString();
      goal["product"] = source.product;
      goal["target_version"] = source.targetVersion;
      goal["slice"] = slice;
      goal["source"]["product"] = source.product;
      goal["source"]["source_id"] = source.sourceId;
      goal["source"]["target_version"] = source.targetVersion;
      const auto declaredStatus =
          NormalizeVersionGoalStatus(rawGoal.get("status", "Unknown").asString());
      goal["declared_status"] = declaredStatus;
      goal["evidence_quality"] =
          rawGoal.get("evidence_quality", "unclear").asString();
      goal["gap_state"] = rawGoal.get("gap_state", "").asString();
      goal["rationale"] = rawGoal.get("rationale", "").asString();
      goal["linked_refs"] = Json::arrayValue;
      goal["resolved_refs"] = Json::arrayValue;
      goal["missing_refs"] = Json::arrayValue;
      goal["stale_refs"] = Json::arrayValue;
      goal["closed_ticket_refs"] = Json::arrayValue;
      goal["implemented_unverified_refs"] = Json::arrayValue;
      goal["evidence_backed_refs"] = Json::arrayValue;
      goal["diagnostics"] = Json::arrayValue;

      size_t linkedWorkRefs = 0;
      size_t closedTickets = 0;
      size_t evidenceBacked = 0;
      size_t implementedUnverified = 0;
      size_t blockedRefs = 0;
      size_t missingRefs = 0;
      size_t staleRefs = 0;
      size_t directEvidenceRefs = 0;

      const auto& refs = rawGoal["linked_refs"];
      if (refs.isArray()) {
        for (const auto& rawRef : refs) {
          auto ref = VersionGoalLogicalRef(rawRef, source.product);
          if (!ref.isObject() || VersionGoalRefId(ref).empty()) {
            continue;
          }
          goal["linked_refs"].append(ref);
          const auto refProduct = ref.get("product", source.product).asString();
          const auto refKind = VersionGoalRefKind(ref);
          const auto refId = VersionGoalRefId(ref);
          const auto target = VersionGoalRefTarget(ref, source.product);

          std::string itemKey;
          if (refKind == "uid") {
            const auto uidIt = keyByUid.find(ProductItemKey(refProduct, refId));
            if (uidIt != keyByUid.end()) {
              itemKey = uidIt->second;
            }
          } else {
            itemKey = ProductItemKey(refProduct, refId);
          }
          const auto itemIt = itemByKey.find(itemKey);
          if (itemIt == itemByKey.end()) {
            ++missingRefs;
            goal["missing_refs"].append(ref);
            appendGoalDiagnostic(goal, VersionGoalDiagnostic(
                "missing_ref", goalId, target,
                "Version goal linked ref is not present in the selected product scope.",
                ref));
            continue;
          }

          const auto item = itemIt->second;
          goal["resolved_refs"].append(ref);
          const auto itemType = item.get("type", "").asString();
          const bool isAdr = itemType == "ADR";
          const bool isTopic = itemType == "Topic";
          const bool isWorkRef = !isAdr && !isTopic && itemType != "Workset";
          const auto state = item.get("state", "").asString();

          if (isAdr) {
            const auto decisionStatus =
                text::ToLower(item.get("decision_status", "").asString());
            if (decisionStatus == "stale" ||
                decisionStatus == "revisit_needed") {
              ++staleRefs;
              goal["stale_refs"].append(ref);
              appendGoalDiagnostic(goal, VersionGoalDiagnostic(
                  "stale_ref", goalId, target,
                  "ADR ref is stale or marked for revisit before this roadmap goal can be trusted.",
                  ref));
            }
            continue;
          }
          if (!isWorkRef) {
            continue;
          }

          ++linkedWorkRefs;
          if (IsBlockedTicketState(state)) {
            ++blockedRefs;
          }
          const bool closed = IsClosedTicketState(state);
          if (closed) {
            ++closedTickets;
            goal["closed_ticket_refs"].append(ref);
          }

          auto detail = evidenceDetailFor(item);
          if (detail.isMember("error")) {
            ++missingRefs;
            appendGoalDiagnostic(goal, VersionGoalDiagnostic(
                "evidence_lookup_failed", goalId, target,
                "Linked work item evidence lookup failed for the roadmap projection.",
                ref));
            continue;
          }
          const bool evidenceComplete =
              detail["evidence"].get("complete", false).asBool();
          const bool doneGatePassed =
              detail["item"]["gate_status"]["done"]["state"].asString() ==
              "passed";
          if (refKind == "evidence") {
            ++directEvidenceRefs;
          }
          if (closed && evidenceComplete && doneGatePassed) {
            ++evidenceBacked;
            goal["evidence_backed_refs"].append(ref);
          } else if (closed) {
            ++implementedUnverified;
            goal["implemented_unverified_refs"].append(ref);
          }
          if (ContentContainsAny(detail["item"].get("content", "").asString(),
                                 {"stale", "drift", "outdated", "timed out"})) {
            ++staleRefs;
            goal["stale_refs"].append(ref);
            appendGoalDiagnostic(goal, VersionGoalDiagnostic(
                "stale_ref", goalId, target,
                "Linked work item contains stale/drift/outdated evidence terms.",
                ref));
          }
        }
      }

      if (goal["linked_refs"].empty()) {
        appendGoalDiagnostic(goal, VersionGoalDiagnostic(
            "missing_ref", goalId, goalId,
            "Version goal has no linked refs; status remains unsupported."));
      }
      if (IsStaleEvidenceQuality(goal["evidence_quality"].asString())) {
        ++staleRefs;
        appendGoalDiagnostic(goal, VersionGoalDiagnostic(
            "stale_ref", goalId, goalId,
            "Version goal evidence quality is stale or contradicting."));
      }
      if (text::ToLower(goal["evidence_quality"].asString()) == "missing") {
        appendGoalDiagnostic(goal, VersionGoalDiagnostic(
            "missing_evidence", goalId, goalId,
            "Version goal declares missing evidence."));
      }

      const bool evidenceChainComplete =
          linkedWorkRefs > 0 && missingRefs == 0 && staleRefs == 0 &&
          evidenceBacked == linkedWorkRefs;
      goal["evidence_chain_complete"] = evidenceChainComplete;
      goal["linked_work_ref_count"] = static_cast<Json::UInt64>(linkedWorkRefs);
      goal["closed_ticket_count"] = static_cast<Json::UInt64>(closedTickets);
      goal["implemented_unverified_count"] =
          static_cast<Json::UInt64>(implementedUnverified);
      goal["evidence_backed_count"] = static_cast<Json::UInt64>(evidenceBacked);
      goal["blocked_ref_count"] = static_cast<Json::UInt64>(blockedRefs);
      goal["missing_ref_count"] = static_cast<Json::UInt64>(missingRefs);
      goal["stale_ref_count"] = static_cast<Json::UInt64>(staleRefs);
      goal["direct_evidence_ref_count"] =
          static_cast<Json::UInt64>(directEvidenceRefs);
      goal["cut_defer_decision"] =
          declaredStatus == "Cut" || declaredStatus == "Deferred";

      if (declaredStatus == "Done" && !evidenceChainComplete) {
        appendGoalDiagnostic(goal, VersionGoalDiagnostic(
            "done_requires_evidence", goalId, goalId,
            "Done roadmap goals require closed linked work and evidence-backed Done gates."));
      }

      std::string projectedStatus = "Unknown";
      if (declaredStatus == "Cut" || declaredStatus == "Deferred") {
        projectedStatus = declaredStatus;
      } else if (blockedRefs > 0 || declaredStatus == "Blocked") {
        projectedStatus = "Blocked";
      } else if (staleRefs > 0 ||
                 (missingRefs > 0 && !goal["resolved_refs"].empty()) ||
                 declaredStatus == "At Risk") {
        projectedStatus = "At Risk";
      } else if (evidenceChainComplete) {
        projectedStatus = "Done";
      } else if (closedTickets > 0) {
        projectedStatus = "Implemented/Unverified";
      } else if (evidenceBacked > 0 || declaredStatus == "Partial") {
        projectedStatus = "Partial";
      }
      goal["status"] = projectedStatus;
      goal["status_reason"] =
          projectedStatus == "Done"
              ? "All linked work refs are closed and evidence-backed."
              : (projectedStatus == "Implemented/Unverified"
                     ? "Linked work is closed but lacks a complete evidence chain."
                     : (projectedStatus == "Cut" || projectedStatus == "Deferred"
                            ? "Goal status comes from an explicit cut/defer decision."
                            : "Projection preserves gaps instead of inferring completion."));

      response["status_counts"][projectedStatus] = static_cast<Json::UInt64>(
          response["status_counts"].get(projectedStatus, 0U).asUInt64() + 1U);
      response["goals"].append(goal);
      response["slices"][slice].append(goal);
    }
  }

  response["goal_count"] = static_cast<Json::UInt64>(response["goals"].size());
  response["diagnostic_count"] =
      static_cast<Json::UInt64>(response["diagnostics"].size());
  response["empty"] = response["goals"].empty();
  return response;
}

Json::Value BacklogWebviewService::BuildDecisionDebtRadar(
    const ItemQueryOptions& options) {
  Json::Value response(Json::objectValue);
  response["schema"] = "kob.backboard.decision_debt_radar.v1";
  response["view"] = "Decision Debt / ADR Revisit Radar";
  response["read_only"] = true;
  response["mutation_allowed"] = false;
  response["starts_agent"] = false;
  response["dispatches_work"] = false;
  response["advisory_only"] = true;
  response["filters_ignored_for_ref_resolution"] = true;
  response["empty_state"] =
      "No ADR lifecycle records were found for the selected product scope.";
  response["rows"] = Json::arrayValue;
  response["diagnostics"] = Json::arrayValue;
  response["warnings"] = Json::arrayValue;
  response["category_counts"] = Json::objectValue;
  response["decision_status_counts"] = Json::objectValue;
  for (const auto& category : DecisionRadarCategories()) {
    response["category_counts"][category] = 0U;
  }

  const auto selectedProducts = ResolveSelectedProducts(options.products);
  response["products"] = Json::arrayValue;
  for (const auto& product : selectedProducts) {
    response["products"].append(product);
  }
  if (selectedProducts.empty()) {
    response["empty"] = true;
    return response;
  }

  ItemQueryOptions scanOptions;
  scanOptions.products = selectedProducts;
  scanOptions.limit = 1000;
  scanOptions.offset = 0;
  scanOptions.forceRefresh = options.forceRefresh;
  auto items = QueryItems(scanOptions);
  if (items.isMember("error")) {
    response["error"] = items["error"];
    response["error_code"] =
        items.get("error_code", "decision_radar.items_failed");
    return response;
  }
  while (items["offset"].asUInt64() + items["items"].size() <
         items["total"].asUInt64()) {
    scanOptions.offset = items["offset"].asUInt64() + items["items"].size();
    auto page = QueryItems(scanOptions);
    if (page.isMember("error")) {
      response["error"] = page["error"];
      response["error_code"] =
          page.get("error_code", "decision_radar.items_failed");
      return response;
    }
    for (const auto& item : page["items"]) {
      items["items"].append(item);
    }
    items["warnings"] = MergeWarnings(items["warnings"], page["warnings"]);
    items["limit"] = page["limit"];
    items["offset"] = 0U;
  }
  response["warnings"] = items["warnings"];
  response["query_total"] = items.get("total", 0U);
  response["scanned_items"] = static_cast<Json::UInt64>(items["items"].size());

  std::map<std::string, Json::Value> itemByKey;
  std::map<std::string, Json::Value> adrByKey;
  std::vector<Json::Value> adrItems;
  for (const auto& item : items["items"]) {
    const auto product = item.get("product", "").asString();
    const auto id = item.get("id", "").asString();
    if (product.empty() || id.empty()) {
      continue;
    }
    const auto key = ProductItemKey(product, id);
    itemByKey[key] = item;
    if (item.get("type", "").asString() == "ADR") {
      adrByKey[key] = item;
      adrItems.push_back(item);
    }
  }
  std::sort(adrItems.begin(), adrItems.end(),
            [](const Json::Value& lhs, const Json::Value& rhs) {
              return std::make_tuple(lhs.get("product", "").asString(),
                                     lhs.get("id", "").asString()) <
                     std::make_tuple(rhs.get("product", "").asString(),
                                     rhs.get("id", "").asString());
            });

  std::map<std::string, Json::Value> detailByKey;
  auto evidenceDetailFor = [&](const Json::Value& item) -> Json::Value {
    const auto product = item.get("product", "").asString();
    const auto id = item.get("id", "").asString();
    const auto key = ProductItemKey(product, id);
    const auto cached = detailByKey.find(key);
    if (cached != detailByKey.end()) {
      return cached->second;
    }
    auto detail = GetEvidenceDetail(product, id, options.forceRefresh);
    detailByKey[key] = detail;
    return detail;
  };

  auto appendRowDiagnostic = [&](Json::Value& row,
                                 const Json::Value& diagnostic) {
    row["diagnostics"].append(diagnostic);
    response["diagnostics"].append(diagnostic);
  };

  for (const auto& adr : adrItems) {
    const auto product = adr.get("product", "").asString();
    const auto adrId = adr.get("id", "").asString();
    if (product.empty() || adrId.empty()) {
      continue;
    }

    Json::Value row(Json::objectValue);
    row["product"] = product;
    row["adr_id"] = adrId;
    row["title"] = adr.get("title", adrId).asString();
    row["adr_ref"] = MakeLogicalRef(product, "", adrId);
    row["decision_status"] =
        NormalizeDecisionStatus(adr.get("decision_status", "").asString());
    row["declared_decision_status"] =
        adr.get("decision_status", "").asString();
    row["revisit_condition"] =
        adr.get("revisit_condition", "").asString().empty()
            ? "none recorded"
            : adr.get("revisit_condition", "").asString();
    row["affected_refs"] = Json::arrayValue;
    row["evidence_refs"] = Json::arrayValue;
    row["superseded_by"] = Json::arrayValue;
    row["missing_refs"] = Json::arrayValue;
    row["diagnostics"] = Json::arrayValue;
    row["categories"] = Json::arrayValue;
    row["advisory_only"] = true;
    row["mutation_allowed"] = false;
    row["starts_agent"] = false;
    row["dispatches_work"] = false;

    const auto normalizedStatus = row["decision_status"].asString();
    response["decision_status_counts"][normalizedStatus] =
        static_cast<Json::UInt64>(
            response["decision_status_counts"]
                .get(normalizedStatus, 0U)
                .asUInt64() +
            1U);

    if (normalizedStatus == "metadata_gap") {
      appendRowDiagnostic(
          row,
          DecisionRadarDiagnostic(
              "metadata_gap", adrId, DecisionRadarTarget(product, adrId),
              "ADR is missing decision_status lifecycle metadata.",
              row["adr_ref"]));
    } else if (normalizedStatus == "superseded") {
      AppendDecisionCategory(row, "superseded");
    } else if (normalizedStatus == "stale") {
      AppendDecisionCategory(row, "stale");
    } else if (normalizedStatus == "revisit_needed") {
      AppendDecisionCategory(row, "revisit_needed");
    }

    if (adr["feature_refs"].empty()) {
      appendRowDiagnostic(
          row,
          DecisionRadarDiagnostic(
              "missing_ref", adrId, DecisionRadarTarget(product, adrId),
              "ADR lifecycle metadata has no impacted feature or Product Map node refs.",
              row["adr_ref"]));
    }
    for (const auto& rawRef : adr["feature_refs"]) {
      const auto [featureProduct, featureId] =
          SplitReferenceProduct(rawRef.asString(), product);
      if (featureId.empty()) {
        continue;
      }
      auto ref = MakeLogicalRef(featureProduct, featureId);
      AppendUniqueJson(row["affected_refs"], ref);
      if (itemByKey.find(ProductItemKey(featureProduct, featureId)) ==
          itemByKey.end()) {
        AppendUniqueJson(row["missing_refs"], ref);
        appendRowDiagnostic(
            row,
            DecisionRadarDiagnostic(
                "missing_ref", adrId,
                DecisionRadarTarget(featureProduct, featureId),
                "ADR affected feature or Product Map node ref is not present in the selected product scope.",
                ref));
      }
    }

    if (adr["evidence_refs"].empty()) {
      AppendDecisionCategory(row, "evidence_challenged");
      appendRowDiagnostic(
          row,
          DecisionRadarDiagnostic(
              "missing_evidence", adrId, DecisionRadarTarget(product, adrId),
              "ADR has no evidence refs; missing support is shown as a gap, not inferred.",
              row["adr_ref"]));
    }
    for (const auto& rawRef : adr["evidence_refs"]) {
      const auto [evidenceProduct, evidenceId] =
          SplitReferenceProduct(rawRef.asString(), product);
      if (evidenceId.empty()) {
        continue;
      }
      auto ref = MakeLogicalRef(evidenceProduct, evidenceId, "", evidenceId);
      AppendUniqueJson(row["evidence_refs"], ref);
      const auto evidenceIt =
          itemByKey.find(ProductItemKey(evidenceProduct, evidenceId));
      if (evidenceIt == itemByKey.end()) {
        AppendDecisionCategory(row, "evidence_challenged");
        AppendUniqueJson(row["missing_refs"], ref);
        appendRowDiagnostic(
            row,
            DecisionRadarDiagnostic(
                "missing_ref", adrId,
                DecisionRadarTarget(evidenceProduct, evidenceId),
                "ADR evidence ref is not present in the selected product scope.",
                ref));
        continue;
      }

      const auto detail = evidenceDetailFor(evidenceIt->second);
      if (detail.isMember("error")) {
        AppendDecisionCategory(row, "evidence_challenged");
        appendRowDiagnostic(
            row,
            DecisionRadarDiagnostic(
                "evidence_lookup_failed", adrId,
                DecisionRadarTarget(evidenceProduct, evidenceId),
                "ADR linked evidence could not be inspected for the radar projection.",
                ref));
        continue;
      }
      if (!detail["evidence"].get("complete", false).asBool()) {
        AppendDecisionCategory(row, "evidence_challenged");
        appendRowDiagnostic(
            row,
            DecisionRadarDiagnostic(
                "evidence_incomplete", adrId,
                DecisionRadarTarget(evidenceProduct, evidenceId),
                "ADR linked evidence exists but is incomplete.",
                ref));
      }
    }

    for (const auto& rawRef : adr["superseded_by"]) {
      const auto [targetProduct, targetAdrId] =
          SplitReferenceProduct(rawRef.asString(), product);
      if (targetAdrId.empty()) {
        continue;
      }
      auto ref = MakeLogicalRef(targetProduct, "", targetAdrId);
      AppendUniqueJson(row["superseded_by"], ref);
      AppendDecisionCategory(row, "superseded");
      if (adrByKey.find(ProductItemKey(targetProduct, targetAdrId)) ==
          adrByKey.end()) {
        AppendUniqueJson(row["missing_refs"], ref);
        appendRowDiagnostic(
            row,
            DecisionRadarDiagnostic(
                "missing_ref", adrId,
                DecisionRadarTarget(targetProduct, targetAdrId),
                "ADR supersession ref is not present in the selected product scope.",
                ref));
      }
    }

    if (ContentContainsAny(adr.get("content", "").asString(),
                           {"stale", "drift", "outdated"})) {
      AppendDecisionCategory(row, "stale");
    }
    if (row["categories"].empty()) {
      AppendDecisionCategory(row, "active");
    }
    row["radar_status"] = DecisionRadarPrimaryStatus(row);
    row["current_signal"] = DecisionRadarSignalText(row);
    row["recommended_human_review_action"] = DecisionRadarActionText(row);

    for (const auto& category : row["categories"]) {
      response["category_counts"][category.asString()] =
          static_cast<Json::UInt64>(
              response["category_counts"]
                  .get(category.asString(), 0U)
                  .asUInt64() +
              1U);
    }
    response["rows"].append(row);
  }

  response["row_count"] = static_cast<Json::UInt64>(response["rows"].size());
  response["diagnostic_count"] =
      static_cast<Json::UInt64>(response["diagnostics"].size());
  response["empty"] = response["rows"].empty();
  return response;
}

Json::Value BacklogWebviewService::SaveReviewDecisionDraft(
    const Json::Value& request) {
  try {
    const auto product = JsonStringField(request, "product");
    const auto itemId = JsonStringField(request, "item_id");
    const auto actorAlias = JsonStringField(request, "actor_alias");
    const auto lane = JsonStringField(request, "lane");
    const auto reasonCode = JsonStringField(request, "reason_code");
    if (product.empty() || product == "all" || !IsValidProductName(product)) {
      return MakeError("review_decision.product_required", "pass a single valid product for review decision drafts");
    }
    if (itemId.empty()) {
      return MakeError("review_decision.item_required", "pass item_id for review decision drafts");
    }
    if (actorAlias.empty()) {
      return MakeError("review_decision.actor_required", "pass actor_alias for review decision drafts");
    }
    if (lane.empty() || reasonCode.empty()) {
      return MakeError("review_decision.context_required", "pass lane and reason_code for review decision drafts");
    }

    auto item = GetItem(product, itemId, true);
    if (item.isMember("error")) {
      return item;
    }

    const auto now = std::chrono::system_clock::now();
    const auto nowText = ReviewTimestampText(now);
    const auto productRoot = ProductRoot(product);
    const auto draftPath = ReviewDecisionDraftPath(productRoot, itemId, actorAlias);

    Json::Value existing(Json::objectValue);
    const bool hadExisting = ReadJsonFile(draftPath, existing) && existing.isObject();

    Json::Value record(Json::objectValue);
    record["status"] = "draft";
    record["product"] = product;
    record["item_id"] = itemId;
    record["lane"] = lane;
    record["reason_code"] = reasonCode;
    auto suggestedDecision = JsonStringField(request, "suggested_decision");
    if (suggestedDecision.empty()) {
      suggestedDecision = JsonStringField(request, "suggested_human_decision");
    }
    record["suggested_decision"] = suggestedDecision;
    record["human_decision"] = JsonStringField(request, "human_decision");
    record["rationale"] = JsonStringField(request, "rationale");
    record["actor_alias"] = actorAlias;
    record["target_state"] = JsonStringField(request, "target_state");
    record["source_detector"] = JsonStringField(request, "source_detector").empty()
        ? "backboard-review-inbox"
        : JsonStringField(request, "source_detector");
    record["supersedes"] = JsonStringField(request, "supersedes");
    record["empty"] = record["rationale"].asString().empty();
    record["draft_created_at"] = hadExisting && existing.isMember("draft_created_at")
        ? existing["draft_created_at"].asString()
        : nowText;
    record["draft_updated_at"] = nowText;
    record["agent_started"] = false;
    record["dispatch_started"] = false;

    WriteJsonFile(draftPath, record);

    Json::Value out(Json::objectValue);
    out["status"] = "draft";
    out["record"] = record;
    out["path"] = std::filesystem::relative(draftPath, productRoot).generic_string();
    out["updated_existing"] = hadExisting;
    out["empty"] = record["empty"].asBool();
    out["agent_started"] = false;
    out["dispatch_started"] = false;
    return out;
  } catch (const std::exception& e) {
    return MakeError("review_decision.draft_failed", e.what());
  }
}

Json::Value BacklogWebviewService::DiscardReviewDecisionDraft(
    const Json::Value& request) {
  try {
    const auto product = JsonStringField(request, "product");
    const auto itemId = JsonStringField(request, "item_id");
    const auto actorAlias = JsonStringField(request, "actor_alias");
    if (product.empty() || product == "all" || !IsValidProductName(product)) {
      return MakeError("review_decision.product_required", "pass a single valid product for discarded review decision drafts");
    }
    if (itemId.empty()) {
      return MakeError("review_decision.item_required", "pass item_id for discarded review decision drafts");
    }
    if (actorAlias.empty()) {
      return MakeError("review_decision.actor_required", "pass actor_alias for discarded review decision drafts");
    }

    auto item = GetItem(product, itemId, true);
    if (item.isMember("error")) {
      return item;
    }

    const auto productRoot = ProductRoot(product);
    const auto draftPath = ReviewDecisionDraftPath(productRoot, itemId, actorAlias);
    const bool hadExisting = std::filesystem::exists(draftPath);
    if (hadExisting) {
      std::filesystem::remove(draftPath);
    }

    Json::Value out(Json::objectValue);
    out["status"] = "discarded";
    out["discarded_existing"] = hadExisting;
    out["path"] = std::filesystem::relative(draftPath, productRoot).generic_string();
    out["record"] = MissingReviewDecisionDraft(product, itemId, actorAlias);
    out["agent_started"] = false;
    out["dispatch_started"] = false;
    return out;
  } catch (const std::exception& e) {
    return MakeError("review_decision.discard_failed", e.what());
  }
}

Json::Value BacklogWebviewService::SubmitReviewDecision(
    const Json::Value& request) {
  try {
    const auto product = JsonStringField(request, "product");
    const auto itemId = JsonStringField(request, "item_id");
    const auto actorAlias = JsonStringField(request, "actor_alias");
    const auto lane = JsonStringField(request, "lane");
    const auto reasonCode = JsonStringField(request, "reason_code");
    const auto humanDecision = JsonStringField(request, "human_decision");
    if (product.empty() || product == "all" || !IsValidProductName(product)) {
      return MakeError("review_decision.product_required", "pass a single valid product for submitted review decisions");
    }
    if (itemId.empty()) {
      return MakeError("review_decision.item_required", "pass item_id for submitted review decisions");
    }
    if (actorAlias.empty()) {
      return MakeError("review_decision.actor_required", "pass actor_alias for submitted review decisions");
    }
    if (lane.empty() || reasonCode.empty() || humanDecision.empty()) {
      return MakeError("review_decision.record_required", "pass lane, reason_code, and human_decision before submitting review decisions");
    }

    auto itemDetail = GetItem(product, itemId, true);
    if (itemDetail.isMember("error")) {
      return itemDetail;
    }
    const auto item = itemDetail["item"];
    const auto requestedAction = FindReviewAction(lane, humanDecision);
    if (!requestedAction) {
      return MakeError("review_decision.action_invalid", "human_decision is not valid for the requested review lane");
    }
    const auto actionTargetState = JsonStringField(*requestedAction, "target_state");
    const auto requestedTargetState = JsonStringField(request, "target_state");
    if (!requestedTargetState.empty() && requestedTargetState != actionTargetState) {
      return MakeError("review_decision.target_state_mismatch", "target_state does not match the selected review lane action");
    }
    const auto targetState = actionTargetState;
    const auto rationale = JsonStringField(request, "rationale");
    if (JsonBoolField(*requestedAction, "requires_rationale") && rationale.empty()) {
      return MakeError("review_decision.rationale_required", "this review action requires a non-empty rationale");
    }
    const auto humanDecisionLower = text::ToLower(humanDecision);
    const auto targetStateLower = text::ToLower(targetState);
    const auto currentStateLower = text::ToLower(item.get("state", "").asString());
    const bool highRisk = JsonBoolField(*requestedAction, "requires_confirmation") ||
        targetStateLower == "done" || targetStateLower == "dropped" ||
        humanDecisionLower.find("accept_evidence_risk") != std::string::npos ||
        humanDecisionLower.find("accept_risk") != std::string::npos ||
        humanDecisionLower.find("accept risk") != std::string::npos ||
        humanDecisionLower.find("reopen") != std::string::npos ||
        (currentStateLower == "done" && !targetState.empty() && targetStateLower != "done");
    if (highRisk && !JsonBoolField(request, "confirmed")) {
      auto error = MakeError("review_decision.confirmation_required", "explicit confirmation is required before submitting this high-risk review action");
      Json::Value transition(Json::objectValue);
      transition["attempted"] = false;
      transition["applied"] = false;
      transition["parent_synced"] = false;
      transition["outcome"] = "pending_confirmation";
      transition["diagnostics"] = Json::arrayValue;
      transition["diagnostics"].append("explicit confirmation is required before transition policy can run");
      error["transition"] = transition;
      return error;
    }

    const auto now = std::chrono::system_clock::now();
    const auto nowText = ReviewTimestampText(now);
    const auto productRoot = ProductRoot(product);
    const auto submittedDir = productRoot / "_meta" / "review-decisions" /
        "submitted" / SafeFileToken(itemId);
    const auto recordPath = UniqueJsonPath(submittedDir /
        (ReviewTimestampFileToken(now) + "-" + SafeFileToken(humanDecision) + ".json"));

    Json::Value transition(Json::objectValue);
    transition["attempted"] = false;
    transition["applied"] = false;
    transition["parent_synced"] = false;
    transition["outcome"] = "skipped";
    transition["diagnostics"] = Json::arrayValue;
    std::optional<kano::backlog_core::BacklogItem> transitionItem;
    if (!targetState.empty()) {
      auto parsedState = kano::backlog_core::parse_item_state(targetState);
      if (!parsedState) {
        return MakeError("review_decision.target_state_invalid", "target_state is not a recognized KOB item state: " + targetState);
      }
      auto currentState = kano::backlog_core::parse_item_state(item.get("state", "").asString());
      if (!currentState) {
        return MakeError("review_decision.current_state_invalid", "current item state is not a recognized KOB item state");
      }
      auto action = ReviewActionForTransition(*currentState, *parsedState);
      if (!action) {
        return MakeError("review_decision.target_state_invalid", "target_state cannot be requested by a review decision: " + targetState);
      }
      transition["attempted"] = true;
      transition["outcome"] = "blocked";
      transitionItem = kano::backlog_core::BacklogItem{};
      transitionItem->id = itemId;
      transitionItem->state = *currentState;
      transitionItem->updated = item.get("updated", "").asString();
      const auto oldState = transitionItem->state;
      transition["old_state"] = kano::backlog_core::to_string(oldState);
      const auto message = "Human review decision: " + humanDecision +
          (JsonStringField(request, "rationale").empty() ? "" : "; " + JsonStringField(request, "rationale"));
      try {
        kano::backlog_core::StateMachine::transition(
            *transitionItem, *action, std::optional<std::string>(actorAlias),
            std::optional<std::string>(message));
        transition["policy_status"] = "accepted";
        transition["new_state"] = kano::backlog_core::to_string(transitionItem->state);
      } catch (const std::exception& e) {
        transitionItem = std::nullopt;
        transition["policy_status"] = "rejected";
        transition["new_state"] = targetState;
        transition["error"] = e.what();
        transition["diagnostics"].append(e.what());
      }
    }

    Json::Value record(Json::objectValue);
    record["status"] = "submitted";
    record["product"] = product;
    record["item_id"] = itemId;
    record["lane"] = lane;
    record["reason_code"] = reasonCode;
    auto suggestedDecision = JsonStringField(request, "suggested_decision");
    if (suggestedDecision.empty()) {
      suggestedDecision = JsonStringField(request, "suggested_human_decision");
    }
    record["suggested_decision"] = suggestedDecision;
    record["human_decision"] = humanDecision;
    record["rationale"] = JsonStringField(request, "rationale");
    record["actor_alias"] = actorAlias;
    record["target_state"] = targetState;
    record["created_at"] = nowText;
    record["submitted_at"] = nowText;
    record["source_detector"] = JsonStringField(request, "source_detector").empty()
        ? "backboard-review-inbox"
        : JsonStringField(request, "source_detector");
    record["supersedes"] = JsonStringField(request, "supersedes");
    record["confirmed"] = JsonBoolField(request, "confirmed");
    record["high_risk"] = highRisk;
    record["transition"] = transition;
    record["agent_started"] = false;
    record["dispatch_started"] = false;

    WriteJsonFile(recordPath, record);

    if (transitionItem) {
      ApplyTransitionToMarkdown(productRoot, item, *transitionItem);
      transition["applied"] = true;
      transition["outcome"] = "applied";
      record["transition"] = transition;
      WriteJsonFile(recordPath, record);
      cacheByProduct.erase(product);
    }

    Json::Value out(Json::objectValue);
    out["status"] = "submitted";
    out["record"] = record;
    out["path"] = std::filesystem::relative(recordPath, productRoot).generic_string();
    out["agent_started"] = false;
    out["dispatch_started"] = false;
    return out;
  } catch (const std::exception& e) {
    return MakeError("review_decision.submit_failed", e.what());
  }
}

Json::Value BacklogWebviewService::GetEvidenceDetail(const std::string& product,
                                                      const std::string& id,
                                                     bool forceRefresh) {
  Json::Value response(Json::objectValue);
  auto detail = GetItem(product, id, forceRefresh);
  if (detail.isMember("error")) {
    return detail;
  }
  const auto item = detail["item"];
  response["item"] = item;
  response["evidence"] = BuildEvidenceSummary(item);
  response["review_decision_history"] = BuildReviewDecisionHistory(
      ProductRoot(item.get("product", product).asString()),
      item.get("product", product).asString(), item.get("id", id).asString());
  response["worklog_events"] = Json::arrayValue;
  for (const auto& line : ExtractWorklogLines(item.get("content", "").asString())) {
    Json::Value event(Json::objectValue);
    event["timestamp"] = ExtractTimestamp(line);
    event["agent"] = ExtractAgent(line);
    event["kind"] = InferEventKind(line);
    event["text"] = line;
    response["worklog_events"].append(event);
  }
  return response;
}

Json::Value BacklogWebviewService::BuildTopicHome(const std::string& topic,
                                                  const ItemQueryOptions& options) {
  Json::Value response(Json::objectValue);
  response["topic"] = Trim(topic);
  response["topics"] = Json::arrayValue;
  response["items"] = Json::arrayValue;
  response["counts_by_state"] = Json::objectValue;
  response["read_only"] = true;

  auto items = QueryItems(options);
  if (items.isMember("error")) {
    return items;
  }
  const auto selectedTopic = Trim(topic);
  for (const auto& item : items["items"]) {
    if (item["type"].asString() == "Topic") {
      if (selectedTopic.empty() || ItemMatchesTopic(item, selectedTopic)) {
        response["topics"].append(item);
      }
      continue;
    }
    if (!selectedTopic.empty() && !ItemMatchesTopic(item, selectedTopic)) {
      continue;
    }
    response["items"].append(item);
    const auto state = item["state"].asString().empty() ? "Unknown" : item["state"].asString();
    response["counts_by_state"][state] =
        response["counts_by_state"].get(state, 0).asUInt64() + 1U;
  }
  response["missing_topic_metadata"] =
      !selectedTopic.empty() && response["topics"].empty();
  return response;
}

Json::Value BacklogWebviewService::BuildDependencyGraph(const ItemQueryOptions& options,
                                                         const std::string& itemId,
                                                         const std::string& topic,
                                                         GraphQueryCaps caps,
                                                         std::optional<std::string> mode,
                                                         const std::string& rootProduct) {
  Json::Value response(Json::objectValue);
  response["nodes"] = Json::arrayValue;
  response["edges"] = Json::arrayValue;
  response["missing_nodes"] = Json::arrayValue;
  response["invalid_refs"] = Json::arrayValue;
  response["dependency_cycles"] = Json::arrayValue;
  response["diagnostics"] = Json::arrayValue;
  response["read_only"] = true;
  response["edge_list_debug"] = true;
  response["visualization"]["kind"] = "first-party-svg";
  response["visualization"]["layout"] = "deterministic-layered";
  const auto graphMode = ResolveGraphMode(std::move(mode));
  response["mode"] = graphMode.preset->id;
  response["mode_defaulted"] = !graphMode.explicitMode || graphMode.fallbackUsed;
  response["mode_preset"] = GraphModePresetJson(*graphMode.preset);
  response["mode_presets"] = Json::arrayValue;
  for (const auto& preset : GraphModePresets()) {
    response["mode_presets"].append(GraphModePresetJson(preset));
  }
  if (graphMode.explicitMode) {
    response["mode_requested"] = graphMode.requested;
  }

  auto items = QueryItems(options);
  if (items.isMember("error")) {
    return items;
  }

  caps.maxDepth = std::min(caps.maxDepth, size_t{32});
  caps.maxChildrenPerNode = std::min(caps.maxChildrenPerNode, size_t{1000});
  caps.maxTotalNodes = std::min(caps.maxTotalNodes, size_t{1000});
  caps.maxTotalEdges = std::min(caps.maxTotalEdges, size_t{1000});
  response["max_depth"] = static_cast<Json::UInt64>(caps.maxDepth);
  response["max_children_per_node"] =
      static_cast<Json::UInt64>(caps.maxChildrenPerNode);
  response["max_total_nodes"] = static_cast<Json::UInt64>(caps.maxTotalNodes);
  response["max_total_edges"] = static_cast<Json::UInt64>(caps.maxTotalEdges);
  response["node_limit"] = static_cast<Json::UInt64>(caps.maxTotalNodes);
  response["edge_limit"] = static_cast<Json::UInt64>(caps.maxTotalEdges);
  response["query_limit"] = items["limit"];
  response["query_offset"] = items["offset"];
  response["query_total"] = items["total"];
  response["truncated"] =
      items["total"].asUInt64() >
      (items["offset"].asUInt64() + items["items"].size());

  auto itemKey = [](const Json::Value& item) {
    return item["product"].asString() + ":" + item["id"].asString();
  };

  std::map<std::string, Json::Value> allByKey;
  std::map<std::string, std::vector<std::string>> keysByBareId;
  for (const auto& item : items["items"]) {
    const auto key = itemKey(item);
    allByKey[key] = item;
    keysByBareId[item["id"].asString()].push_back(key);
  }

  std::vector<std::string> rootCandidates;
  if (!itemId.empty()) {
    if (!rootProduct.empty()) {
      const auto key = rootProduct + ":" + itemId;
      const auto itemIt = allByKey.find(key);
      if (itemIt != allByKey.end() &&
          (topic.empty() || ItemMatchesTopic(itemIt->second, topic))) {
        rootCandidates.push_back(key);
      }
    } else {
      const auto bareIt = keysByBareId.find(itemId);
      if (bareIt != keysByBareId.end()) {
        for (const auto& key : bareIt->second) {
          const auto itemIt = allByKey.find(key);
          if (itemIt != allByKey.end() &&
              (topic.empty() || ItemMatchesTopic(itemIt->second, topic))) {
            rootCandidates.push_back(key);
          }
        }
      }
    }
  }
  std::sort(rootCandidates.begin(), rootCandidates.end());
  rootCandidates.erase(std::unique(rootCandidates.begin(), rootCandidates.end()),
                       rootCandidates.end());
  const bool bAmbiguousRoot = rootCandidates.size() > 1;
  std::optional<std::string> rootItemKey;
  if (rootCandidates.size() == 1) {
    rootItemKey = rootCandidates.front();
  }

  std::set<std::string> activeKeys;
  if (rootItemKey) {
    activeKeys.insert(*rootItemKey);
    const bool bIncludeDirectChildren =
        !graphMode.explicitMode ||
        (graphMode.preset->id != "dependency" &&
         graphMode.preset->id != "structure");
    if (bIncludeDirectChildren) {
      const auto& rootItem = allByKey.at(*rootItemKey);
      const auto selectedProduct = rootItem["product"].asString();
      const auto selectedItemId = rootItem["id"].asString();
      for (const auto& [key, item] : allByKey) {
        if (item["product"].asString() == selectedProduct &&
            item["parent"].asString() == selectedItemId &&
            (topic.empty() || ItemMatchesTopic(item, topic))) {
          activeKeys.insert(key);
        }
      }
    }
  } else if (itemId.empty()) {
    for (const auto& [key, item] : allByKey) {
      if (topic.empty() || ItemMatchesTopic(item, topic)) {
        activeKeys.insert(key);
      }
    }
  }

  std::map<std::string, Json::Value> nodesByKey;
  Json::Value edges(Json::arrayValue);
  std::set<std::string> edgeKeys;
  std::map<std::string, std::vector<std::string>> dependencyAdjacency;
  std::set<std::string> dependencyAdjacencyKeys;
  std::map<std::string, std::set<std::string>> semanticDownstreamByKey;
  bool graphTruncated = response["truncated"].asBool();
  size_t hiddenNodeCount = 0;
  size_t hiddenEdgeCount = 0;

  auto appendDiagnostic = [&](const std::string& code,
                              const std::string& target,
                              const std::string& message) {
    for (const auto& diagnostic : response["diagnostics"]) {
      if (diagnostic["code"].asString() == code &&
          diagnostic["target"].asString() == target) {
        return;
      }
    }
    Json::Value diagnostic(Json::objectValue);
    diagnostic["code"] = code;
    diagnostic["target"] = target;
    diagnostic["message"] = message;
    response["diagnostics"].append(diagnostic);
  };

  if (graphMode.unknownMode) {
    appendDiagnostic(
        "graph_unknown_mode", graphMode.requested,
        "Unknown graph mode requested; falling back to the dependency preset.");
  }
  if (bAmbiguousRoot) {
    appendDiagnostic(
        "graph_root_ambiguous", itemId,
        "Multiple compatible graph roots share this item ID; provide root_product to select one.");
  } else if (!itemId.empty() && rootCandidates.empty()) {
    appendDiagnostic(
        "graph_root_not_found", itemId,
        "No compatible graph root matched the requested item ID and root product.");
  }

  auto markHiddenNode = [&](const std::string& code,
                            const std::string& target,
                            const std::string& message) {
    ++hiddenNodeCount;
    graphTruncated = true;
    appendDiagnostic(code, target, message);
    if (code != "graph_node_limit_truncated" &&
        nodesByKey.size() >= caps.maxTotalNodes) {
      appendDiagnostic("graph_node_limit_truncated", "graph",
                       "Dependency graph node cap hid additional nodes.");
    }
  };

  auto markHiddenEdge = [&](const std::string& code,
                            const std::string& target,
                            const std::string& message) {
    ++hiddenEdgeCount;
    graphTruncated = true;
    appendDiagnostic(code, target, message);
    if (code != "graph_edge_limit_truncated" &&
        edges.size() >= caps.maxTotalEdges) {
      appendDiagnostic("graph_edge_limit_truncated", "graph",
                       "Dependency graph edge cap hid additional edges.");
    }
  };

  auto appendNode = [&](const Json::Value& node) {
    const auto key = node["id"].asString();
    if (key.empty() || nodesByKey.count(key) > 0) {
      return;
    }
    if (nodesByKey.size() >= caps.maxTotalNodes) {
      markHiddenNode("graph_node_limit_truncated", "graph",
                     "Dependency graph node cap hid additional nodes.");
      return;
    }
    nodesByKey[key] = node;
  };

  auto appendItemNode = [&](const Json::Value& item) {
    Json::Value node(Json::objectValue);
    node["id"] = itemKey(item);
    node["item_id"] = item["id"].asString();
    node["product"] = item["product"].asString();
    node["label"] = item["title"].asString();
    node["kind"] = item["type"].asString();
    node["state"] = item["state"].asString();
    node["missing"] = false;
    appendNode(node);
  };

  auto appendTopicNode = [&](const std::string& itemTopic) {
    Json::Value node(Json::objectValue);
    node["id"] = "topic:" + itemTopic;
    node["label"] = itemTopic;
    node["kind"] = "Topic";
    node["state"] = "open";
    node["missing"] = false;
    appendNode(node);
  };

  auto appendInvalidRef = [&](const std::string& sourceKey,
                              const std::string& kind,
                              const std::string& ref) {
    Json::Value invalid(Json::objectValue);
    invalid["source"] = sourceKey;
    invalid["kind"] = kind;
    invalid["ref"] = ref;
    response["invalid_refs"].append(invalid);
  };

  auto appendMissingNode = [&](const std::string& sourceKey,
                               const std::string& kind,
                               const std::string& ref,
                               const std::string& targetKey) {
    Json::Value missing(Json::objectValue);
    missing["id"] = targetKey;
    missing["ref"] = ref;
    missing["source"] = sourceKey;
    missing["kind"] = kind;
    response["missing_nodes"].append(missing);

    Json::Value node(Json::objectValue);
    node["id"] = targetKey;
    node["item_id"] = ref;
    node["product"] = targetKey.find(':') == std::string::npos
                          ? ""
                          : targetKey.substr(0, targetKey.find(':'));
    node["label"] = ref;
    node["kind"] = "Missing";
    node["state"] = "unresolved";
    node["missing"] = true;
    appendNode(node);
  };

  struct RefTarget {
    std::string product;
    std::string itemId;
    std::string key;
    std::string display;
    bool valid = false;
  };

  auto resolveRef = [&](const std::string& rawRef,
                        const std::string& defaultProduct) {
    RefTarget target;
    target.display = CleanListToken(rawRef);
    if (target.display.empty()) {
      return target;
    }
    const auto colon = target.display.find(':');
    if (colon != std::string::npos) {
      target.product = Trim(target.display.substr(0, colon));
      target.itemId = Trim(target.display.substr(colon + 1));
    } else {
      target.product = defaultProduct;
      target.itemId = Trim(target.display);
    }

    static const std::regex productRegex("^[A-Za-z0-9._-]+$");
    static const std::regex itemIdRegex("^[A-Z][A-Z0-9]*-[A-Z]+-[0-9]+$");
    target.valid = std::regex_match(target.product, productRegex) &&
                   std::regex_match(target.itemId, itemIdRegex);
    if (!target.valid) {
      return target;
    }

    target.key = target.product + ":" + target.itemId;
    if (colon == std::string::npos && allByKey.count(target.key) == 0) {
      const auto bareIt = keysByBareId.find(target.itemId);
      if (bareIt != keysByBareId.end() && bareIt->second.size() == 1) {
        target.key = bareIt->second.front();
        target.product = target.key.substr(0, target.key.find(':'));
      }
    }
    return target;
  };

  auto ensureRefNode = [&](const std::string& sourceKey,
                           const std::string& kind,
                           const RefTarget& target) {
    if (!target.valid) {
      appendInvalidRef(sourceKey, kind, target.display);
      return;
    }
    activeKeys.insert(target.key);
    const auto targetIt = allByKey.find(target.key);
    if (targetIt != allByKey.end()) {
      appendItemNode(targetIt->second);
    } else {
      appendMissingNode(sourceKey, kind, target.display, target.key);
    }
  };

  auto recordSemanticDependency = [&](const std::string& blockerKey,
                                      const std::string& blockedKey) {
    if (blockerKey.empty() || blockedKey.empty()) {
      return;
    }
    if (allByKey.count(blockerKey) == 0 || allByKey.count(blockedKey) == 0) {
      return;
    }
    semanticDownstreamByKey[blockerKey].insert(blockedKey);
  };

  for (const auto& [key, item] : allByKey) {
    for (const auto& ref : item["links"]["blocks"]) {
      const auto target = resolveRef(ref.asString(), item["product"].asString());
      if (target.valid) {
        recordSemanticDependency(key, target.key);
      }
    }
    for (const auto& ref : item["links"]["blocked_by"]) {
      const auto target = resolveRef(ref.asString(), item["product"].asString());
      if (target.valid) {
        recordSemanticDependency(target.key, key);
      }
    }
  }

  auto appendEdge = [&](const std::string& from,
                        const std::string& to,
                        const std::string& kind,
                        const std::string& semantic,
                        const std::string& source) {
    if (from.empty() || to.empty()) {
      return;
    }
    const auto edgeKey = from + "\n" + to + "\n" + kind;
    if (!edgeKeys.insert(edgeKey).second) {
      return;
    }
    if (edges.size() >= caps.maxTotalEdges) {
      markHiddenEdge("graph_edge_limit_truncated", "graph",
                     "Dependency graph edge cap hid additional edges.");
      return;
    }
    if (nodesByKey.count(from) == 0 || nodesByKey.count(to) == 0) {
      markHiddenEdge("graph_node_limit_truncated", "graph",
                     "Dependency graph node cap hid edges attached to hidden nodes.");
      return;
    }
    Json::Value edge(Json::objectValue);
    edge["from"] = from;
    edge["to"] = to;
    edge["kind"] = kind;
    edge["semantic"] = semantic;
    edge["source"] = source;
    edge["dependency"] = semantic == "dependency";
    edges.append(edge);
    if (semantic == "dependency") {
      const auto semanticEdgeKey = from + "\n" + to;
      if (dependencyAdjacencyKeys.insert(semanticEdgeKey).second) {
        dependencyAdjacency[from].push_back(to);
      }
    }
  };

  const auto includeEdgeKind = [&](const std::string& kind) {
    static const std::set<std::string> kLegacyBroadEdgeKinds = {
        "parent", "blocks", "blocked_by", "relates", "topic-membership"};
    const auto& edgeKinds = graphMode.explicitMode
                                ? graphMode.preset->defaultEdgeKinds
                                : kLegacyBroadEdgeKinds;
    return edgeKinds.count(kind) > 0;
  };

  for (const auto& key : activeKeys) {
    const auto itemIt = allByKey.find(key);
    if (itemIt != allByKey.end()) {
      appendItemNode(itemIt->second);
    }
  }

  std::set<std::string> expandedKeys;
  std::map<std::string, size_t> expandedDepthByKey;
  std::map<std::string, size_t> depthByKey;
  std::deque<std::string> expansionQueue;
  std::set<std::string> queuedKeys;
  auto queueForExpansion = [&](const std::string& key) {
    if (allByKey.count(key) > 0 && queuedKeys.insert(key).second) {
      expansionQueue.push_back(key);
    }
  };
  for (const auto& key : activeKeys) {
    depthByKey[key] = 0;
    queueForExpansion(key);
  }

  auto shouldExpandRef = [&](const std::string& sourceKey,
                             const RefTarget& target,
                             size_t& childCount,
                             const bool countChildRef) {
    if (!target.valid) {
      return true;
    }
    if (countChildRef && childCount >= caps.maxChildrenPerNode) {
      markHiddenNode("graph_children_truncated", sourceKey,
                     "Dependency graph child cap hid additional references from this node.");
      markHiddenEdge("graph_children_truncated", sourceKey,
                     "Dependency graph child cap hid additional references from this node.");
      return false;
    }
    const auto depthIt = depthByKey.find(sourceKey);
    const size_t sourceDepth = depthIt == depthByKey.end() ? 0 : depthIt->second;
    if (sourceDepth >= caps.maxDepth) {
      markHiddenNode("graph_depth_truncated", sourceKey,
                     "Dependency graph depth cap hid deeper references from this node.");
      markHiddenEdge("graph_depth_truncated", sourceKey,
                     "Dependency graph depth cap hid deeper references from this node.");
      return false;
    }
    if (countChildRef) {
      ++childCount;
    }
    const size_t targetDepth = sourceDepth + 1;
    const auto targetDepthIt = depthByKey.find(target.key);
    if (targetDepthIt == depthByKey.end() || targetDepth < targetDepthIt->second) {
      depthByKey[target.key] = targetDepth;
      queueForExpansion(target.key);
    }
    return true;
  };

  while (!expansionQueue.empty()) {
    const auto key = expansionQueue.front();
    expansionQueue.pop_front();
    queuedKeys.erase(key);
    const auto itemIt = allByKey.find(key);
    const auto depthIt = depthByKey.find(key);
    if (itemIt == allByKey.end() || depthIt == depthByKey.end()) {
      continue;
    }
    const auto expandedDepthIt = expandedDepthByKey.find(key);
    if (expandedDepthIt != expandedDepthByKey.end() &&
        expandedDepthIt->second <= depthIt->second) {
      continue;
    }
    expandedKeys.insert(key);
    expandedDepthByKey[key] = depthIt->second;
    const auto& item = itemIt->second;
    size_t parentChildCount = 0;
    size_t blocksChildCount = 0;
    size_t blockedByChildCount = 0;
    size_t relatesChildCount = 0;

    if (includeEdgeKind("topic-membership")) {
      for (const auto& itemTopic : SplitCsv(item["topic"].asString())) {
        const auto topicKey = "topic:" + itemTopic;
        appendTopicNode(itemTopic);
        appendEdge(topicKey, key, "topic-membership", "grouping", key);
      }
    }

    const auto parent = item["parent"].asString();
    if (includeEdgeKind("parent") && !parent.empty()) {
      const auto target = resolveRef(parent, item["product"].asString());
      const bool includeRef = shouldExpandRef(key, target, parentChildCount, false);
      if (includeRef) {
        ensureRefNode(key, "parent", target);
      }
      if (includeRef && target.valid) {
        appendEdge(target.key, key, "parent", "structural", key);
      }
    }

    if (includeEdgeKind("blocks")) {
      for (const auto& ref : item["links"]["blocks"]) {
        const auto target = resolveRef(ref.asString(), item["product"].asString());
        const bool includeRef = shouldExpandRef(key, target, blocksChildCount, true);
        if (includeRef) {
          ensureRefNode(key, "blocks", target);
        }
        if (includeRef && target.valid) {
          appendEdge(key, target.key, "blocks", "dependency", key);
        }
      }
    }

    if (includeEdgeKind("blocked_by")) {
      for (const auto& ref : item["links"]["blocked_by"]) {
        const auto target = resolveRef(ref.asString(), item["product"].asString());
        const bool includeRef = shouldExpandRef(key, target, blockedByChildCount, true);
        if (includeRef) {
          ensureRefNode(key, "blocked_by", target);
        }
        if (includeRef && target.valid) {
          appendEdge(target.key, key, "blocked_by", "dependency", key);
        }
      }
    }

    if (includeEdgeKind("relates")) {
      for (const auto& ref : item["links"]["relates"]) {
        const auto target = resolveRef(ref.asString(), item["product"].asString());
        const bool includeRef = shouldExpandRef(key, target, relatesChildCount, true);
        if (includeRef) {
          ensureRefNode(key, "relates", target);
        }
        if (includeRef && target.valid) {
          appendEdge(key, target.key, "relates", "reference", key);
        }
      }
    }
  }

  if (graphMode.explicitMode && graphMode.preset->id == "structure") {
    Json::Value hierarchy(Json::objectValue);
    hierarchy["semantics"] = "explicit_parent_child";
    hierarchy["scope"] = "visible_bounded_hierarchy";
    hierarchy["ordering"] = "stable_item_key";
    hierarchy["topic"] = topic;
    hierarchy["ancestors"] = Json::arrayValue;
    hierarchy["roots"] = Json::arrayValue;
    hierarchy["gaps"] = Json::arrayValue;

    auto isHierarchyItem = [](const Json::Value& item) {
      static const std::set<std::string> kHierarchyTypes = {
          "initiative", "epic", "feature", "userstory", "task",
          "subtask", "bug", "issue"};
      const auto type = text::ToLower(item["type"].asString());
      return !item["id"].asString().empty() &&
             kHierarchyTypes.count(type) > 0;
    };

    std::map<std::string, std::string> parentByKey;
    std::map<std::string, std::vector<std::string>> childrenByParentKey;
    for (const auto& [key, item] : allByKey) {
      if (!isHierarchyItem(item)) {
        continue;
      }
      const auto parentRef = item["parent"].asString();
      if (parentRef.empty()) {
        continue;
      }
      const auto target = resolveRef(parentRef, item["product"].asString());
      if (!target.valid) {
        continue;
      }
      parentByKey[key] = target.key;
      childrenByParentKey[target.key].push_back(key);
    }
    for (auto& [_, children] : childrenByParentKey) {
      std::sort(children.begin(), children.end());
      children.erase(std::unique(children.begin(), children.end()), children.end());
    }

    auto hierarchyEntry = [&](const std::string& key) {
      Json::Value entry(Json::objectValue);
      const auto itemIt = allByKey.find(key);
      if (itemIt == allByKey.end()) {
        entry["canonical_node_key"] = key;
        entry["missing"] = true;
        return entry;
      }
      const auto& item = itemIt->second;
      entry["canonical_node_key"] = key;
      entry["product"] = item["product"].asString();
      entry["item_id"] = item["id"].asString();
      entry["title"] = item["title"].asString();
      entry["kind"] = item["type"].asString();
      entry["state"] = item["state"].asString();
      entry["missing"] = false;
      Json::Value jumpTarget(Json::objectValue);
      jumpTarget["reroot_product"] = item["product"].asString();
      jumpTarget["reroot_item_id"] = item["id"].asString();
      jumpTarget["target_mode"] = "structure";
      entry["jump_target"] = jumpTarget;
      return entry;
    };

    auto appendHierarchyGap = [&](const std::string& code,
                                  const std::string& target,
                                  const std::string& message) {
      Json::Value gap(Json::objectValue);
      gap["code"] = code;
      gap["target"] = target;
      gap["message"] = message;
      hierarchy["gaps"].append(gap);
      appendDiagnostic(code, target, message);
    };

    size_t hierarchyVisibleNodeCount = 0;
    size_t hierarchyHiddenChildCount = 0;
    size_t hierarchyAncestorCount = 0;
    std::set<std::string> hierarchyVisibleKeys;
    auto rememberHierarchyNode = [&](const std::string& key) {
      if (hierarchyVisibleKeys.insert(key).second) {
        ++hierarchyVisibleNodeCount;
      }
    };
    auto recordHiddenHierarchyChildren = [&](const std::string& parentKey,
                                             size_t count,
                                             const std::string& reason) {
      if (count == 0) {
        return;
      }
      hierarchyHiddenChildCount += count;
      hiddenNodeCount += count;
      hiddenEdgeCount += count;
      graphTruncated = true;
      appendDiagnostic("hierarchy_children_truncated", parentKey, reason);
    };

    std::set<std::string> treePath;
    std::function<Json::Value(const std::string&, size_t)> buildHierarchyTree =
        [&](const std::string& key, size_t depth) {
          Json::Value entry = hierarchyEntry(key);
          entry["depth"] = static_cast<Json::UInt64>(depth);
          entry["children"] = Json::arrayValue;
          entry["child_count"] = Json::UInt64{0};
          entry["visible_child_count"] = Json::UInt64{0};
          entry["hidden_child_count"] = Json::UInt64{0};
          entry["children_truncated"] = false;
          if (entry["missing"].asBool()) {
            return entry;
          }

          appendItemNode(allByKey.at(key));
          if (nodesByKey.count(key) == 0) {
            return entry;
          }
          rememberHierarchyNode(key);
          if (!treePath.insert(key).second) {
            appendHierarchyGap("hierarchy_parent_cycle", key,
                               "Recorded parent links form a hierarchy cycle; traversal stopped at this item.");
            entry["children_truncated"] = true;
            return entry;
          }

          std::vector<std::string> children;
          const auto childrenIt = childrenByParentKey.find(key);
          if (childrenIt != childrenByParentKey.end()) {
            for (const auto& childKey : childrenIt->second) {
              const auto childIt = allByKey.find(childKey);
              if (childIt != allByKey.end() && isHierarchyItem(childIt->second) &&
                  (topic.empty() || ItemMatchesTopic(childIt->second, topic))) {
                children.push_back(childKey);
              }
            }
          }
          entry["child_count"] = static_cast<Json::UInt64>(children.size());

          if (depth >= caps.maxDepth) {
            entry["hidden_child_count"] =
                static_cast<Json::UInt64>(children.size());
            entry["children_truncated"] = !children.empty();
            recordHiddenHierarchyChildren(
                key, children.size(),
                "Hierarchy depth cap hid deeper recorded children from this item.");
            treePath.erase(key);
            return entry;
          }

          const size_t visibleChildLimit =
              std::min(children.size(), caps.maxChildrenPerNode);
          for (size_t index = 0; index < visibleChildLimit; ++index) {
            const auto& childKey = children[index];
            appendItemNode(allByKey.at(childKey));
            if (nodesByKey.count(childKey) == 0) {
              const size_t remaining = visibleChildLimit - index;
              hierarchyHiddenChildCount += remaining;
              if (remaining > 1) {
                hiddenNodeCount += remaining - 1;
              }
              hiddenEdgeCount += remaining;
              graphTruncated = true;
              appendDiagnostic(
                  "hierarchy_children_truncated", key,
                  "Hierarchy node cap hid additional recorded children from this item.");
              entry["hidden_child_count"] =
                  entry["hidden_child_count"].asUInt64() + remaining;
              entry["children_truncated"] = true;
              break;
            }
            appendEdge(key, childKey, "parent", "structural", childKey);
            entry["children"].append(buildHierarchyTree(childKey, depth + 1));
          }
          entry["visible_child_count"] =
              static_cast<Json::UInt64>(entry["children"].size());
          const size_t cappedChildren = children.size() - visibleChildLimit;
          if (cappedChildren > 0) {
            entry["hidden_child_count"] =
                entry["hidden_child_count"].asUInt64() + cappedChildren;
            entry["children_truncated"] = true;
            recordHiddenHierarchyChildren(
                key, cappedChildren,
                "Hierarchy child cap hid additional recorded children from this item.");
          }
          treePath.erase(key);
          return entry;
        };

    std::vector<std::string> hierarchyRoots;
    if (rootItemKey) {
      hierarchy["root_kind"] = "item";
      hierarchy["root_item"] = hierarchyEntry(*rootItemKey);
      hierarchyRoots.push_back(*rootItemKey);

      const auto rawParent = allByKey.at(*rootItemKey)["parent"].asString();
      if (!rawParent.empty()) {
        const auto parentTarget = resolveRef(
            rawParent, allByKey.at(*rootItemKey)["product"].asString());
        if (!parentTarget.valid) {
          appendHierarchyGap("hierarchy_parent_invalid", rawParent,
                             "The selected root has an invalid recorded parent ref.");
        } else if (allByKey.count(parentTarget.key) == 0) {
          ensureRefNode(*rootItemKey, "parent", parentTarget);
          appendHierarchyGap("hierarchy_parent_missing", parentTarget.key,
                             "The selected root's recorded parent is missing from the bounded query corpus.");
        } else {
          hierarchy["parent"] = hierarchyEntry(parentTarget.key);
        }
      }

      std::set<std::string> ancestorKeys;
      auto currentKey = *rootItemKey;
      for (size_t distance = 1; distance <= caps.maxDepth; ++distance) {
        const auto parentIt = parentByKey.find(currentKey);
        if (parentIt == parentByKey.end()) {
          break;
        }
        const auto& parentKey = parentIt->second;
        if (!ancestorKeys.insert(parentKey).second || parentKey == *rootItemKey) {
          appendHierarchyGap("hierarchy_parent_cycle", parentKey,
                             "Recorded parent links form a hierarchy cycle; ancestor traversal stopped.");
          break;
        }
        const auto itemIt = allByKey.find(parentKey);
        if (itemIt == allByKey.end()) {
          break;
        }
        appendItemNode(itemIt->second);
        appendEdge(parentKey, currentKey, "parent", "structural", currentKey);
        Json::Value ancestor = hierarchyEntry(parentKey);
        ancestor["distance"] = static_cast<Json::UInt64>(distance);
        hierarchy["ancestors"].append(ancestor);
        rememberHierarchyNode(parentKey);
        ++hierarchyAncestorCount;
        currentKey = parentKey;
      }
      if (parentByKey.count(currentKey) > 0 &&
          hierarchyAncestorCount >= caps.maxDepth) {
        hierarchy["ancestor_chain_truncated"] = true;
        ++hiddenNodeCount;
        graphTruncated = true;
        appendDiagnostic("hierarchy_ancestors_truncated", currentKey,
                         "Hierarchy depth cap hid additional recorded ancestors.");
      }
    } else if (itemId.empty() && !topic.empty()) {
      hierarchy["root_kind"] = "topic";
      for (const auto& key : activeKeys) {
        const auto itemIt = allByKey.find(key);
        if (itemIt == allByKey.end() || !isHierarchyItem(itemIt->second)) {
          continue;
        }
        const auto parentIt = parentByKey.find(key);
        if (parentIt == parentByKey.end() || activeKeys.count(parentIt->second) == 0) {
          hierarchyRoots.push_back(key);
        }
      }
      std::sort(hierarchyRoots.begin(), hierarchyRoots.end());
      if (hierarchyRoots.empty() && !activeKeys.empty()) {
        appendHierarchyGap("hierarchy_topic_roots_missing", topic,
                           "Topic items have no acyclic visible hierarchy root in this bounded query.");
      }
    } else {
      hierarchy["root_kind"] = "none";
      appendHierarchyGap("hierarchy_root_required", itemId,
                         "Select an unambiguous item root or topic for hierarchy review.");
    }

    const size_t visibleRootLimit =
        std::min(hierarchyRoots.size(), caps.maxChildrenPerNode);
    for (size_t index = 0; index < visibleRootLimit; ++index) {
      hierarchy["roots"].append(buildHierarchyTree(hierarchyRoots[index], 0));
    }
    if (hierarchyRoots.size() > visibleRootLimit) {
      const size_t hiddenRoots = hierarchyRoots.size() - visibleRootLimit;
      recordHiddenHierarchyChildren(
          topic.empty() ? "hierarchy" : "topic:" + topic, hiddenRoots,
          "Hierarchy root cap hid additional topic roots.");
    }

    Json::Value summary(Json::objectValue);
    summary["root_count"] = static_cast<Json::UInt64>(hierarchyRoots.size());
    summary["visible_root_count"] =
        static_cast<Json::UInt64>(hierarchy["roots"].size());
    summary["ancestor_count"] = static_cast<Json::UInt64>(hierarchyAncestorCount);
    summary["visible_node_count"] =
        static_cast<Json::UInt64>(hierarchyVisibleNodeCount);
    summary["hidden_child_count"] =
        static_cast<Json::UInt64>(hierarchyHiddenChildCount);
    summary["gap_count"] = static_cast<Json::UInt64>(hierarchy["gaps"].size());
    summary["truncated"] = graphTruncated;
    summary["max_depth"] = static_cast<Json::UInt64>(caps.maxDepth);
    summary["max_children_per_node"] =
        static_cast<Json::UInt64>(caps.maxChildrenPerNode);
    summary["max_total_nodes"] = static_cast<Json::UInt64>(caps.maxTotalNodes);
    summary["max_total_edges"] = static_cast<Json::UInt64>(caps.maxTotalEdges);
    hierarchy["summary"] = summary;
    response["hierarchy_summary"] = hierarchy;
  }

  std::map<std::string, size_t> visualLayers;
  for (const auto& [key, node] : nodesByKey) {
    if (StartsWith(key, "topic:")) {
      visualLayers[key] = 0;
    } else if (node.get("missing", false).asBool()) {
      visualLayers[key] = 3;
    } else {
      visualLayers[key] = 1;
    }
  }
  for (const auto& edge : edges) {
    const auto kind = edge["kind"].asString();
    const auto from = edge["from"].asString();
    const auto to = edge["to"].asString();
    if (kind == "blocks" || kind == "blocked_by") {
      visualLayers[from] = std::min(visualLayers[from], size_t{0});
      visualLayers[to] = std::max(visualLayers[to], size_t{2});
    } else if (kind == "parent" || kind == "topic-membership") {
      visualLayers[from] = std::min(visualLayers[from], size_t{0});
      visualLayers[to] = std::max(visualLayers[to], size_t{1});
    } else if (kind == "relates") {
      visualLayers[to] = std::max(visualLayers[to], size_t{2});
    }
  }

  std::set<std::string> visiting;
  std::set<std::string> visited;
  std::set<std::string> emittedCycles;
  std::vector<std::string> path;
  std::function<void(const std::string&)> visit = [&](const std::string& node) {
    if (response["dependency_cycles"].size() >= 10) {
      return;
    }
    if (visiting.count(node) > 0 || visited.count(node) > 0) {
      return;
    }
    visiting.insert(node);
    path.push_back(node);
    const auto edgeIt = dependencyAdjacency.find(node);
    if (edgeIt != dependencyAdjacency.end()) {
      for (const auto& next : edgeIt->second) {
        const auto stackIt = std::find(path.begin(), path.end(), next);
        if (stackIt != path.end()) {
          Json::Value cycle(Json::arrayValue);
          std::ostringstream keyStream;
          for (auto it = stackIt; it != path.end(); ++it) {
            cycle.append(*it);
            keyStream << *it << ">";
          }
          cycle.append(next);
          keyStream << next;
          if (emittedCycles.insert(keyStream.str()).second) {
            response["dependency_cycles"].append(cycle);
          }
          continue;
        }
        visit(next);
      }
    }
    path.pop_back();
    visiting.erase(node);
    visited.insert(node);
  };

  for (const auto& [key, _] : dependencyAdjacency) {
    visit(key);
  }

  for (auto& [key, node] : nodesByKey) {
    node["visual_layer"] = static_cast<Json::UInt64>(visualLayers[key]);
    response["nodes"].append(node);
  }
  response["edges"] = edges;
  response["node_count"] = static_cast<Json::UInt64>(response["nodes"].size());
  response["edge_count"] = static_cast<Json::UInt64>(response["edges"].size());
  response["missing_node_count"] =
      static_cast<Json::UInt64>(response["missing_nodes"].size());
  response["hidden_node_count"] = static_cast<Json::UInt64>(hiddenNodeCount);
  response["hidden_edge_count"] = static_cast<Json::UInt64>(hiddenEdgeCount);
  if (!response["missing_nodes"].empty()) {
    appendDiagnostic("graph_missing_refs", "graph",
                     "Dependency graph includes unresolved item references.");
  }
  response["truncated"] = graphTruncated;
  if (graphMode.explicitMode && graphMode.preset->id == "cycles") {
    auto isVisibleResolvedDependencyNode = [&](const std::string& key) {
      const auto nodeIt = nodesByKey.find(key);
      if (nodeIt == nodesByKey.end() || allByKey.count(key) == 0) {
        return false;
      }
      const auto& node = nodeIt->second;
      return !node.get("missing", false).asBool() &&
             !node.get("item_id", "").asString().empty() &&
             !node.get("product", "").asString().empty() &&
             !StartsWith(key, "topic:");
    };

    std::set<std::string> visibleDependencyVertices;
    std::map<std::string, std::vector<std::string>> visibleDependencyAdjacency;
    std::map<std::string, std::vector<std::string>> visibleDependencyReverseAdjacency;
    for (const auto& [from, targets] : dependencyAdjacency) {
      if (!isVisibleResolvedDependencyNode(from)) {
        continue;
      }
      for (const auto& to : targets) {
        if (!isVisibleResolvedDependencyNode(to)) {
          continue;
        }
        visibleDependencyVertices.insert(from);
        visibleDependencyVertices.insert(to);
        visibleDependencyAdjacency[from].push_back(to);
        visibleDependencyReverseAdjacency[to].push_back(from);
      }
    }

    auto sortAndUnique = [](std::vector<std::string>& values) {
      std::sort(values.begin(), values.end());
      values.erase(std::unique(values.begin(), values.end()), values.end());
    };
    for (const auto& key : visibleDependencyVertices) {
      sortAndUnique(visibleDependencyAdjacency[key]);
      sortAndUnique(visibleDependencyReverseAdjacency[key]);
    }

    std::set<std::string> orderedVisited;
    std::vector<std::string> finishOrder;
    std::function<void(const std::string&)> collectFinishOrder =
        [&](const std::string& key) {
          if (!orderedVisited.insert(key).second) {
            return;
          }
          for (const auto& next : visibleDependencyAdjacency[key]) {
            collectFinishOrder(next);
          }
          finishOrder.push_back(key);
        };
    for (const auto& key : visibleDependencyVertices) {
      collectFinishOrder(key);
    }

    std::set<std::string> componentVisited;
    std::function<void(const std::string&, std::vector<std::string>&)>
        collectComponent = [&](const std::string& key,
                               std::vector<std::string>& members) {
          if (!componentVisited.insert(key).second) {
            return;
          }
          members.push_back(key);
          for (const auto& previous : visibleDependencyReverseAdjacency[key]) {
            collectComponent(previous, members);
          }
        };

    struct CycleAuditGroup {
      std::string canonicalKey;
      Json::Value value;
    };
    std::vector<CycleAuditGroup> groups;
    for (auto orderIt = finishOrder.rbegin(); orderIt != finishOrder.rend(); ++orderIt) {
      if (componentVisited.count(*orderIt) > 0) {
        continue;
      }
      std::vector<std::string> members;
      collectComponent(*orderIt, members);
      std::sort(members.begin(), members.end());
      const bool bSelfLoop =
          members.size() == 1 &&
          std::binary_search(visibleDependencyAdjacency[members.front()].begin(),
                             visibleDependencyAdjacency[members.front()].end(),
                             members.front());
      if (members.size() <= 1 && !bSelfLoop) {
        continue;
      }

      std::ostringstream canonicalKeyStream;
      for (size_t index = 0; index < members.size(); ++index) {
        if (index > 0) {
          canonicalKeyStream << '|';
        }
        canonicalKeyStream << members[index];
      }
      const auto canonicalKey = canonicalKeyStream.str();

      Json::Value group(Json::objectValue);
      group["canonical_key"] = canonicalKey;
      group["member_count"] = static_cast<Json::UInt64>(members.size());
      group["members"] = Json::arrayValue;
      group["offending_edges"] = Json::arrayValue;
      group["involved_products"] = Json::arrayValue;

      std::set<std::string> memberKeys(members.begin(), members.end());
      std::set<std::string> involvedProducts;
      for (const auto& key : members) {
        const auto& node = nodesByKey.at(key);
        const auto product = node["product"].asString();
        const auto itemId = node["item_id"].asString();
        involvedProducts.insert(product);

        Json::Value member(Json::objectValue);
        member["canonical_node_key"] = key;
        member["product"] = product;
        member["item_id"] = itemId;
        member["title"] = node["label"].asString();
        member["kind"] = node["kind"].asString();
        member["state"] = node["state"].asString();
        Json::Value jumpTarget(Json::objectValue);
        jumpTarget["reroot_product"] = product;
        jumpTarget["reroot_item_id"] = itemId;
        jumpTarget["target_mode"] = "cycles";
        member["jump_target"] = jumpTarget;
        group["members"].append(member);
      }

      std::vector<std::pair<std::string, std::string>> offendingEdges;
      for (const auto& from : members) {
        for (const auto& to : visibleDependencyAdjacency[from]) {
          if (memberKeys.count(to) > 0) {
            offendingEdges.emplace_back(from, to);
          }
        }
      }
      std::sort(offendingEdges.begin(), offendingEdges.end());
      offendingEdges.erase(std::unique(offendingEdges.begin(), offendingEdges.end()),
                           offendingEdges.end());
      for (const auto& [from, to] : offendingEdges) {
        Json::Value edge(Json::objectValue);
        edge["from"] = from;
        edge["to"] = to;
        edge["direction"] = "blocker_to_blocked";
        group["offending_edges"].append(edge);
      }

      for (const auto& product : involvedProducts) {
        group["involved_products"].append(product);
      }
      group["crosses_product_boundary"] = involvedProducts.size() > 1;
      groups.push_back({canonicalKey, group});
    }
    std::sort(groups.begin(), groups.end(),
              [](const CycleAuditGroup& left, const CycleAuditGroup& right) {
                return left.canonicalKey < right.canonicalKey;
              });

    Json::Value cycleAudit(Json::objectValue);
    cycleAudit["semantics"] = "strongly_connected_dependency_groups";
    cycleAudit["scope"] = "visible_bounded_dependency_graph";
    cycleAudit["edge_direction"] = "blocker_to_blocked";
    cycleAudit["edge_direction_note"] =
        "Dependency edges are normalized from blocker to blocked; cycle groups include only accepted visible resolved dependency edges in this bounded graph.";
    cycleAudit["groups"] = Json::arrayValue;
    for (const auto& group : groups) {
      cycleAudit["groups"].append(group.value);
    }

    size_t visibleDependencyEdgeCount = 0;
    for (const auto& [_, targets] : visibleDependencyAdjacency) {
      visibleDependencyEdgeCount += targets.size();
    }
    Json::Value summary(Json::objectValue);
    summary["group_count"] = static_cast<Json::UInt64>(groups.size());
    summary["visible_dependency_node_count"] =
        static_cast<Json::UInt64>(visibleDependencyVertices.size());
    summary["visible_dependency_edge_count"] =
        static_cast<Json::UInt64>(visibleDependencyEdgeCount);
    summary["graph_truncated"] = graphTruncated;
    summary["max_depth"] = static_cast<Json::UInt64>(caps.maxDepth);
    summary["max_children_per_node"] =
        static_cast<Json::UInt64>(caps.maxChildrenPerNode);
    summary["max_total_nodes"] = static_cast<Json::UInt64>(caps.maxTotalNodes);
    summary["max_total_edges"] = static_cast<Json::UInt64>(caps.maxTotalEdges);
    cycleAudit["summary"] = summary;
    response["cycle_audit"] = cycleAudit;
  }
  if (graphMode.explicitMode && graphMode.preset->id == "dependency" &&
      rootItemKey &&
      nodesByKey.count(*rootItemKey) > 0) {
    const auto dependencyPairKey = [](const std::string& from,
                                      const std::string& to) {
      return from + "\n" + to;
    };
    auto isResolvedItemNode = [&](const std::string& key) {
      const auto nodeIt = nodesByKey.find(key);
      if (nodeIt == nodesByKey.end()) {
        return false;
      }
      const auto& node = nodeIt->second;
      return !node.get("missing", false).asBool() &&
             !node.get("item_id", "").asString().empty() &&
             !node.get("product", "").asString().empty() &&
             !StartsWith(key, "topic:");
    };

    std::map<std::string, std::set<std::string>> visibleDownstream;
    std::map<std::string, std::set<std::string>> visibleUpstream;
    std::set<std::string> visibleDependencyPairs;
    for (const auto& edge : response["edges"]) {
      if (!edge.get("dependency", false).asBool()) {
        continue;
      }
      const auto from = edge["from"].asString();
      const auto to = edge["to"].asString();
      if (from.empty() || to.empty()) {
        continue;
      }
      const auto pairKey = dependencyPairKey(from, to);
      if (!visibleDependencyPairs.insert(pairKey).second) {
        continue;
      }
      visibleDownstream[from].insert(to);
      visibleUpstream[to].insert(from);
    }

    struct ChainVisit {
      std::string key;
      size_t distance = 0;
      std::vector<std::string> path;
    };

    auto pathContains = [](const std::vector<std::string>& path,
                           const std::string& key) {
      return std::find(path.begin(), path.end(), key) != path.end();
    };

    std::map<std::string, size_t> upstreamDistance;
    std::map<std::string, std::vector<std::string>> upstreamPaths;
    std::vector<ChainVisit> upstreamQueue;
    const auto directUpstreamIt = visibleUpstream.find(*rootItemKey);
    if (directUpstreamIt != visibleUpstream.end()) {
      for (const auto& upstreamKey : directUpstreamIt->second) {
        upstreamQueue.push_back({upstreamKey, 1, {upstreamKey, *rootItemKey}});
      }
    }
    std::set<std::string> seenUpstream;
    for (size_t index = 0; index < upstreamQueue.size(); ++index) {
      const auto visit = upstreamQueue[index];
      if (!seenUpstream.insert(visit.key).second || !isResolvedItemNode(visit.key)) {
        continue;
      }
      upstreamDistance[visit.key] = visit.distance;
      upstreamPaths[visit.key] = visit.path;
      const auto nextIt = visibleUpstream.find(visit.key);
      if (nextIt == visibleUpstream.end()) {
        continue;
      }
      for (const auto& upstreamKey : nextIt->second) {
        if (pathContains(visit.path, upstreamKey)) {
          continue;
        }
        auto nextPath = visit.path;
        nextPath.insert(nextPath.begin(), upstreamKey);
        upstreamQueue.push_back({upstreamKey, visit.distance + 1, nextPath});
      }
    }

    std::map<std::string, size_t> downstreamDistance;
    std::map<std::string, std::vector<std::string>> downstreamPaths;
    std::vector<ChainVisit> downstreamQueue;
    const auto directDownstreamIt = visibleDownstream.find(*rootItemKey);
    if (directDownstreamIt != visibleDownstream.end()) {
      for (const auto& downstreamKey : directDownstreamIt->second) {
        downstreamQueue.push_back({downstreamKey, 1, {*rootItemKey, downstreamKey}});
      }
    }
    std::set<std::string> seenDownstream;
    for (size_t index = 0; index < downstreamQueue.size(); ++index) {
      const auto visit = downstreamQueue[index];
      if (!seenDownstream.insert(visit.key).second || !isResolvedItemNode(visit.key)) {
        continue;
      }
      downstreamDistance[visit.key] = visit.distance;
      downstreamPaths[visit.key] = visit.path;
      const auto nextIt = visibleDownstream.find(visit.key);
      if (nextIt == visibleDownstream.end()) {
        continue;
      }
      for (const auto& downstreamKey : nextIt->second) {
        if (pathContains(visit.path, downstreamKey)) {
          continue;
        }
        auto nextPath = visit.path;
        nextPath.push_back(downstreamKey);
        downstreamQueue.push_back({downstreamKey, visit.distance + 1, nextPath});
      }
    }

    auto pathToJson = [&](const std::vector<std::string>& path) {
      Json::Value pathJson(Json::arrayValue);
      for (const auto& key : path) {
        pathJson.append(key);
      }
      return pathJson;
    };

    auto pathItemIdsToJson = [&](const std::vector<std::string>& path) {
      Json::Value pathJson(Json::arrayValue);
      for (const auto& key : path) {
        const auto nodeIt = nodesByKey.find(key);
        pathJson.append(nodeIt == nodesByKey.end()
                            ? key
                            : nodeIt->second.get("item_id", key).asString());
      }
      return pathJson;
    };

    auto makeChainEntry = [&](const std::string& key,
                              size_t distance,
                              const std::string& direction,
                              const std::vector<std::string>& path) {
      const auto& node = nodesByKey[key];
      const auto id = node.get("item_id", key).asString();
      const auto label = node.get("label", id).asString();
      Json::Value entry(Json::objectValue);
      entry["id"] = id;
      entry["item_id"] = id;
      entry["canonical_node_key"] = key;
      entry["node_key"] = key;
      entry["product"] = node.get("product", "").asString();
      entry["title"] = label;
      entry["label"] = label;
      entry["state"] = node.get("state", "").asString();
      entry["kind"] = node.get("kind", "").asString();
      entry["distance"] = static_cast<Json::UInt64>(distance);
      entry["direct"] = distance == 1;
      entry["direction"] = direction;
      entry["path"] = pathToJson(path);
      entry["path_item_ids"] = pathItemIdsToJson(path);
      entry["path_length"] = static_cast<Json::UInt64>(distance);
      entry["path_count"] = Json::UInt64{1};
      return entry;
    };

    auto visibleDownstreamImpact = [&](const std::string& key) {
      std::set<std::string> seen;
      std::vector<std::string> queue = {key};
      size_t impact = 0;
      for (size_t index = 0; index < queue.size(); ++index) {
        const auto current = queue[index];
        const auto nextIt = visibleDownstream.find(current);
        if (nextIt == visibleDownstream.end()) {
          continue;
        }
        for (const auto& next : nextIt->second) {
          if (!seen.insert(next).second) {
            continue;
          }
          if (isResolvedItemNode(next)) {
            ++impact;
          }
          queue.push_back(next);
        }
      }
      return impact;
    };

    Json::Value blockerChain(Json::objectValue);
    blockerChain["root_item"] = makeChainEntry(*rootItemKey, 0, "root", {*rootItemKey});
    blockerChain["edge_direction_note"] =
        "Dependency edges are normalized as blocker -> blocked; links.blocks and links.blocked_by both remain visible as source metadata without double-counting semantic paths.";
    blockerChain["upstream_blockers"] = Json::arrayValue;
    blockerChain["downstream_blocked_items"] = Json::arrayValue;
    blockerChain["root_blockers"] = Json::arrayValue;
    blockerChain["jump_targets"] = Json::arrayValue;

    for (const auto& [key, distance] : upstreamDistance) {
      blockerChain["upstream_blockers"].append(
          makeChainEntry(key, distance, "upstream_blocker", upstreamPaths[key]));
    }
    for (const auto& [key, distance] : downstreamDistance) {
      blockerChain["downstream_blocked_items"].append(
          makeChainEntry(key, distance, "downstream_blocked_item", downstreamPaths[key]));
    }

    struct RootBlockerCandidate {
      std::string key;
      size_t visibleImpact = 0;
      size_t distance = 0;
    };
    std::vector<RootBlockerCandidate> rootBlockerCandidates;
    for (const auto& [key, distance] : upstreamDistance) {
      const auto upstreamIt = visibleUpstream.find(key);
      const bool hasVisiblePredecessor =
          upstreamIt != visibleUpstream.end() && !upstreamIt->second.empty();
      if (!hasVisiblePredecessor) {
        rootBlockerCandidates.push_back(
            {key, visibleDownstreamImpact(key), distance});
      }
    }
    std::sort(rootBlockerCandidates.begin(), rootBlockerCandidates.end(),
              [](const RootBlockerCandidate& left,
                 const RootBlockerCandidate& right) {
                if (left.visibleImpact != right.visibleImpact) {
                  return left.visibleImpact > right.visibleImpact;
                }
                if (left.distance != right.distance) {
                  return left.distance < right.distance;
                }
                return left.key < right.key;
              });

    Json::Value rankingBasis(Json::objectValue);
    rankingBasis["uses_priority"] = false;
    rankingBasis["summary"] =
        "Root blockers are ordered by visible bounded downstream impact, then shorter visible path to the selected item, then canonical node key; this is not business priority.";
    rankingBasis["ordering"] =
        "visible_downstream_impact_desc,path_to_selected_item_asc,canonical_node_key_asc";
    rankingBasis["bounded_graph"] = true;
    blockerChain["ranking_basis"] = rankingBasis;

    size_t rank = 1;
    for (const auto& candidate : rootBlockerCandidates) {
      auto entry = makeChainEntry(candidate.key, candidate.distance,
                                  "root_blocker", upstreamPaths[candidate.key]);
      entry["rank"] = static_cast<Json::UInt64>(rank++);
      entry["visible_bounded_downstream_impact"] =
          static_cast<Json::UInt64>(candidate.visibleImpact);
      entry["ranking_note"] = rankingBasis["summary"].asString();
      blockerChain["root_blockers"].append(entry);
    }

    auto appendJumpTarget = [&](const std::string& key,
                                const std::string& direction,
                                size_t distance,
                                const std::string& reason) {
      if (!isResolvedItemNode(key)) {
        return;
      }
      auto target = makeChainEntry(key, distance, direction, {key});
      target["reroot_item_id"] = target["item_id"].asString();
      target["reroot_product"] = target["product"].asString();
      target["target_mode"] = "dependency";
      target["reason"] = reason;
      Json::Value targetCaps(Json::objectValue);
      targetCaps["max_depth"] = static_cast<Json::UInt64>(caps.maxDepth);
      targetCaps["max_children_per_node"] =
          static_cast<Json::UInt64>(caps.maxChildrenPerNode);
      targetCaps["max_total_nodes"] = static_cast<Json::UInt64>(caps.maxTotalNodes);
      targetCaps["max_total_edges"] = static_cast<Json::UInt64>(caps.maxTotalEdges);
      target["target_caps"] = targetCaps;
      blockerChain["jump_targets"].append(target);
    };

    std::set<std::string> emittedJumpTargets;
    for (const auto& candidate : rootBlockerCandidates) {
      if (emittedJumpTargets.insert(candidate.key).second) {
        appendJumpTarget(candidate.key, "jump_to_root_blocker", candidate.distance,
                         "Reroot on this upstream root blocker.");
      }
    }
    for (const auto& [key, distance] : upstreamDistance) {
      if (emittedJumpTargets.insert(key).second) {
        appendJumpTarget(key, "jump_to_upstream_blocker", distance,
                         "Reroot on this visible upstream blocker.");
      }
    }
    for (const auto& [key, distance] : downstreamDistance) {
      if (emittedJumpTargets.insert(key).second) {
        appendJumpTarget(key, "jump_to_downstream_blocked_item", distance,
                         "Reroot on this visible downstream blocked item.");
      }
    }

    std::set<std::string> selectedPathPairs;
    for (const auto& candidate : rootBlockerCandidates) {
      const auto pathIt = upstreamPaths.find(candidate.key);
      if (pathIt == upstreamPaths.end()) {
        continue;
      }
      const auto& path = pathIt->second;
      for (size_t index = 1; index < path.size(); ++index) {
        selectedPathPairs.insert(dependencyPairKey(path[index - 1], path[index]));
      }
    }

    std::set<std::string> chainContextKeys;
    chainContextKeys.insert(*rootItemKey);
    for (const auto& [key, _] : upstreamDistance) {
      chainContextKeys.insert(key);
    }

    std::set<std::string> countedParallelBranches;
    std::set<std::string> countedTruncatedBranches;
    for (const auto& key : chainContextKeys) {
      const auto downstreamIt = semanticDownstreamByKey.find(key);
      if (downstreamIt == semanticDownstreamByKey.end()) {
        continue;
      }
      for (const auto& downstreamKey : downstreamIt->second) {
        const auto pairKey = dependencyPairKey(key, downstreamKey);
        if (selectedPathPairs.count(pairKey) == 0) {
          countedParallelBranches.insert(pairKey);
        }
        if (visibleDependencyPairs.count(pairKey) == 0) {
          countedTruncatedBranches.insert(pairKey);
        }
      }
    }
    size_t truncatedBranchCount = countedTruncatedBranches.size();
    blockerChain["parallel_branch_count"] =
        static_cast<Json::UInt64>(countedParallelBranches.size());
    blockerChain["truncated_branch_count"] =
        static_cast<Json::UInt64>(truncatedBranchCount);

    Json::Value summary(Json::objectValue);
    summary["bounded_query"] = true;
    summary["max_depth"] = static_cast<Json::UInt64>(caps.maxDepth);
    summary["max_children_per_node"] =
        static_cast<Json::UInt64>(caps.maxChildrenPerNode);
    summary["max_total_nodes"] = static_cast<Json::UInt64>(caps.maxTotalNodes);
    summary["max_total_edges"] = static_cast<Json::UInt64>(caps.maxTotalEdges);
    summary["truncated"] = graphTruncated;
    summary["hidden_node_count"] = static_cast<Json::UInt64>(hiddenNodeCount);
    summary["hidden_edge_count"] = static_cast<Json::UInt64>(hiddenEdgeCount);
    summary["missing_node_count"] =
        static_cast<Json::UInt64>(response["missing_nodes"].size());
    summary["invalid_ref_count"] =
        static_cast<Json::UInt64>(response["invalid_refs"].size());
    summary["visible_dependency_edge_count"] =
        static_cast<Json::UInt64>(visibleDependencyPairs.size());
    summary["upstream_blocker_count"] =
        static_cast<Json::UInt64>(blockerChain["upstream_blockers"].size());
    summary["downstream_blocked_item_count"] =
        static_cast<Json::UInt64>(blockerChain["downstream_blocked_items"].size());
    summary["root_blocker_count"] =
        static_cast<Json::UInt64>(blockerChain["root_blockers"].size());
    summary["parallel_branch_count"] =
        blockerChain["parallel_branch_count"].asUInt64();
    summary["truncated_branch_count"] =
        blockerChain["truncated_branch_count"].asUInt64();
    blockerChain["summary"] = summary;

    response["blocker_chain"] = blockerChain;
  }
  return response;
}

Json::Value BacklogWebviewService::ExpandGraphNeighborhood(
    const ItemQueryOptions& options,
    const std::string& itemId,
    const std::string& rootProduct,
    const GraphExpansionKind expansion,
    GraphQueryCaps caps) {
  caps.maxDepth = 1;
  caps.maxChildrenPerNode =
      std::min(caps.maxChildrenPerNode, size_t{1000});
  caps.maxTotalNodes = std::min(caps.maxTotalNodes, size_t{1000});
  caps.maxTotalEdges = std::min(caps.maxTotalEdges, size_t{1000});

  Json::Value response(Json::objectValue);
  response["schema"] = "kob.backboard.graph_expansion.v1";
  response["read_only"] = true;
  response["expansion"] = GraphExpansionKindName(expansion);
  response["root"] = Json::nullValue;
  response["nodes"] = Json::arrayValue;
  response["edges"] = Json::arrayValue;
  response["missing_nodes"] = Json::arrayValue;
  response["invalid_refs"] = Json::arrayValue;
  response["diagnostics"] = Json::arrayValue;
  response["empty_neighborhood"] = true;
  response["truncated"] = false;
  response["scan_truncated"] = false;
  response["scan_limit"] = static_cast<Json::UInt64>(kGraphExpansionScanLimit);
  response["scan_count"] = Json::UInt64{0};
  response["query_total"] = Json::UInt64{0};
  response["query_count"] = Json::UInt64{0};
  response["neighbor_candidate_count"] = Json::UInt64{0};
  response["neighbor_count"] = Json::UInt64{0};
  response["filtered_neighbor_count"] = Json::UInt64{0};
  response["node_count"] = Json::UInt64{0};
  response["edge_count"] = Json::UInt64{0};
  response["missing_node_count"] = Json::UInt64{0};
  response["invalid_ref_count"] = Json::UInt64{0};
  response["hidden_node_count"] = Json::UInt64{0};
  response["hidden_edge_count"] = Json::UInt64{0};
  response["effective_caps"]["max_depth"] = Json::UInt64{1};
  response["effective_caps"]["max_children_per_node"] =
      static_cast<Json::UInt64>(caps.maxChildrenPerNode);
  response["effective_caps"]["max_total_nodes"] =
      static_cast<Json::UInt64>(caps.maxTotalNodes);
  response["effective_caps"]["max_total_edges"] =
      static_cast<Json::UInt64>(caps.maxTotalEdges);

  response["query"]["products"] = Json::arrayValue;
  for (const auto& product : options.products) {
    response["query"]["products"].append(product);
  }
  response["query"]["q"] = options.text;
  response["query"]["states"] = Json::arrayValue;
  for (const auto& state : options.states) {
    response["query"]["states"].append(state);
  }
  response["query"]["types"] = Json::arrayValue;
  for (const auto& type : options.types) {
    response["query"]["types"].append(type);
  }

  auto appendDiagnostic = [&](const std::string& code,
                              const std::string& target,
                              const std::string& message) {
    for (const auto& diagnostic : response["diagnostics"]) {
      if (diagnostic["code"].asString() == code &&
          diagnostic["target"].asString() == target) {
        return;
      }
    }
    Json::Value diagnostic(Json::objectValue);
    diagnostic["code"] = code;
    diagnostic["target"] = target;
    diagnostic["message"] = message;
    response["diagnostics"].append(diagnostic);
  };

  auto sortJsonArray = [](Json::Value& array,
                          const auto& less) {
    std::vector<Json::Value> values;
    values.reserve(array.size());
    for (const auto& value : array) {
      values.push_back(value);
    }
    std::sort(values.begin(), values.end(), less);
    array = Json::arrayValue;
    for (const auto& value : values) {
      array.append(value);
    }
  };

  auto finalize = [&]() {
    sortJsonArray(response["missing_nodes"],
                  [](const Json::Value& left, const Json::Value& right) {
                    return std::make_tuple(left["id"].asString(),
                                           left["kind"].asString(),
                                           left["source"].asString(),
                                           left["ref"].asString()) <
                           std::make_tuple(right["id"].asString(),
                                           right["kind"].asString(),
                                           right["source"].asString(),
                                           right["ref"].asString());
                  });
    sortJsonArray(response["invalid_refs"],
                  [](const Json::Value& left, const Json::Value& right) {
                    return std::make_tuple(left["source"].asString(),
                                           left["kind"].asString(),
                                           left["ref"].asString()) <
                           std::make_tuple(right["source"].asString(),
                                           right["kind"].asString(),
                                           right["ref"].asString());
                  });
    sortJsonArray(response["diagnostics"],
                  [](const Json::Value& left, const Json::Value& right) {
                    return std::make_tuple(left["code"].asString(),
                                           left["target"].asString(),
                                           left["message"].asString()) <
                           std::make_tuple(right["code"].asString(),
                                           right["target"].asString(),
                                           right["message"].asString());
                  });
    response["node_count"] =
        static_cast<Json::UInt64>(response["nodes"].size());
    response["edge_count"] =
        static_cast<Json::UInt64>(response["edges"].size());
    response["missing_node_count"] =
        static_cast<Json::UInt64>(response["missing_nodes"].size());
    response["invalid_ref_count"] =
        static_cast<Json::UInt64>(response["invalid_refs"].size());
    response["empty_neighborhood"] =
        response["neighbor_count"].asUInt64() == 0 &&
        response["edges"].empty();
    return response;
  };

  const auto selectedProducts = ResolveSelectedProducts(options.products);
  std::set<std::string> selectedProductSet(selectedProducts.begin(),
                                           selectedProducts.end());
  response["selected_products"] = Json::arrayValue;
  for (const auto& product : selectedProducts) {
    response["selected_products"].append(product);
  }

  auto canonicalKey = [](const Json::Value& item) {
    return item["product"].asString() + ":" + item["id"].asString();
  };
  const auto query = Trim(options.text);
  auto matchesFilters = [&](const Json::Value& item,
                            const std::string& rawContent) {
    if (!ContainsToken(options.types, item["type"].asString()) ||
        !ContainsToken(options.states, item["state"].asString())) {
      return false;
    }
    return query.empty() ||
           text::ContainsCaseInsensitive(item["id"].asString(), query) ||
           text::ContainsCaseInsensitive(item["title"].asString(), query) ||
           text::ContainsCaseInsensitive(item["product"].asString(), query) ||
           text::ContainsCaseInsensitive(item["topic"].asString(), query) ||
           text::ContainsCaseInsensitive(rawContent, query);
  };

  std::map<std::string, Json::Value> allByKey;
  std::map<std::string, std::vector<std::string>> keysByBareId;
  std::set<std::string> matchingKeys;
  size_t scanCount = 0;
  bool scanTruncated = false;
  for (const auto& product : selectedProducts) {
    LoadProduct(product, options.forceRefresh);
    const auto cacheIt = cacheByProduct.find(product);
    if (cacheIt == cacheByProduct.end()) {
      continue;
    }
    const auto& productCache = cacheIt->second;
    std::vector<std::string> ids;
    ids.reserve(productCache.primaryById.size());
    for (const auto& [id, _] : productCache.primaryById) {
      ids.push_back(id);
    }
    std::sort(ids.begin(), ids.end());
    for (const auto& id : ids) {
      if (scanCount >= kGraphExpansionScanLimit) {
        scanTruncated = true;
        break;
      }
      const auto primaryIt = productCache.primaryById.find(id);
      if (primaryIt == productCache.primaryById.end()) {
        continue;
      }
      const auto& record = productCache.allItems[primaryIt->second];
      auto item = ItemToJson(record, false);
      const auto duplicateIt = productCache.idIndexes.find(id);
      if (duplicateIt != productCache.idIndexes.end()) {
        item["duplicate_count"] =
            static_cast<Json::UInt64>(duplicateIt->second.size());
      }
      const auto key = canonicalKey(item);
      allByKey[key] = item;
      keysByBareId[id].push_back(key);
      ++scanCount;
      if (matchesFilters(item, record.rawContent)) {
        matchingKeys.insert(key);
      }
    }
    if (scanTruncated) {
      break;
    }
  }
  for (auto& [_, keys] : keysByBareId) {
    std::sort(keys.begin(), keys.end());
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
  }
  response["scan_count"] = static_cast<Json::UInt64>(scanCount);
  response["query_total"] = static_cast<Json::UInt64>(matchingKeys.size());
  response["query_count"] = static_cast<Json::UInt64>(matchingKeys.size());
  response["scan_truncated"] = scanTruncated;
  if (scanTruncated) {
    response["truncated"] = true;
    appendDiagnostic(
        "graph_expand_scan_truncated", "graph",
        "Configured-product relation scan reached 20,000 records; expansion completeness is not claimed.");
  }

  const auto requestedItemId = Trim(itemId);
  const auto requestedRootProduct = Trim(rootProduct);
  if (requestedItemId.empty()) {
    appendDiagnostic("graph_expand_root_required", "",
                     "Pass item to expand a one-hop graph neighborhood.");
    return finalize();
  }

  std::optional<std::string> rootKey;
  if (!requestedRootProduct.empty()) {
    const auto key = requestedRootProduct + ":" + requestedItemId;
    if (selectedProductSet.count(requestedRootProduct) == 0) {
      bool rootExists = false;
      if (IsValidProductName(requestedRootProduct)) {
        LoadProduct(requestedRootProduct, options.forceRefresh);
        const auto cacheIt = cacheByProduct.find(requestedRootProduct);
        rootExists = cacheIt != cacheByProduct.end() &&
                     cacheIt->second.primaryById.count(requestedItemId) > 0;
      }
      appendDiagnostic(
          rootExists ? "graph_expand_root_out_of_scope"
                     : "graph_expand_root_not_found",
          key,
          rootExists
              ? "The qualified root exists but is outside the configured product scope."
              : "The qualified graph expansion root was not found.");
      return finalize();
    }
    const auto itemIt = allByKey.find(key);
    if (itemIt == allByKey.end()) {
      appendDiagnostic(
          scanTruncated ? "graph_expand_root_not_found_in_bounded_scan"
                        : "graph_expand_root_not_found",
          key,
          scanTruncated
              ? "The qualified root was not observed before the bounded scan stopped; absence is not claimed."
              : "The qualified graph expansion root was not found.");
      return finalize();
    }
    if (matchingKeys.count(key) == 0) {
      appendDiagnostic(
          "graph_expand_root_filtered", key,
          "The qualified root exists but is excluded by the active q/state/type filters.");
      return finalize();
    }
    rootKey = key;
  } else {
    std::vector<std::string> activeCandidates;
    const auto bareIt = keysByBareId.find(requestedItemId);
    if (bareIt != keysByBareId.end()) {
      for (const auto& key : bareIt->second) {
        if (matchingKeys.count(key) > 0) {
          activeCandidates.push_back(key);
        }
      }
    }
    if (activeCandidates.size() > 1) {
      appendDiagnostic(
          "graph_expand_root_ambiguous", requestedItemId,
          "Multiple filtered roots share this item ID; provide root_product to select one.");
      return finalize();
    }
    if (activeCandidates.size() == 1) {
      rootKey = activeCandidates.front();
    } else if (bareIt != keysByBareId.end() && !bareIt->second.empty()) {
      appendDiagnostic(
          "graph_expand_root_filtered", requestedItemId,
          "The graph expansion root exists but is excluded by the active q/state/type filters.");
      return finalize();
    } else {
      appendDiagnostic(
          scanTruncated ? "graph_expand_root_not_found_in_bounded_scan"
                        : "graph_expand_root_not_found",
          requestedItemId,
          scanTruncated
              ? "The root was not observed before the bounded scan stopped; absence is not claimed."
              : "The graph expansion root was not found in the configured product scope.");
      return finalize();
    }
  }

  const auto& rootItem = allByKey.at(*rootKey);
  auto makeItemNode = [&](const Json::Value& item) {
    Json::Value node(Json::objectValue);
    const auto key = canonicalKey(item);
    node["canonical_node_key"] = key;
    node["id"] = key;
    node["item_id"] = item["id"].asString();
    node["product"] = item["product"].asString();
    node["label"] = item["title"].asString();
    node["kind"] = item["type"].asString();
    node["state"] = item["state"].asString();
    node["missing"] = false;
    return node;
  };
  response["root"] = makeItemNode(rootItem);
  response["root"]["root_product"] = rootItem["product"].asString();
  response["root"]["root_item_id"] = rootItem["id"].asString();
  response["root_product"] = rootItem["product"].asString();
  response["root_item_id"] = rootItem["id"].asString();
  response["root_key"] = *rootKey;
  if (rootItem.get("duplicate_count", 1U).asUInt64() > 1) {
    appendDiagnostic(
        "graph_expand_duplicate_id", *rootKey,
        "The selected product contains duplicate records for this ID; the canonical primary record was used.");
  }

  struct RefTarget {
    std::string product;
    std::string itemId;
    std::string key;
    std::string display;
    bool valid = false;
  };
  auto resolveRef = [&](const std::string& rawRef,
                        const std::string& defaultProduct) {
    RefTarget target;
    target.display = CleanListToken(rawRef);
    if (target.display.empty()) {
      return target;
    }
    const auto [product, refItemId] =
        SplitReferenceProduct(target.display, defaultProduct);
    target.product = product;
    target.itemId = refItemId;
    static const std::regex productRegex("^[A-Za-z0-9._-]+$");
    static const std::regex itemIdRegex("^[A-Z][A-Z0-9]*-[A-Z]+-[0-9]+$");
    target.valid = std::regex_match(target.product, productRegex) &&
                   std::regex_match(target.itemId, itemIdRegex);
    if (!target.valid) {
      return target;
    }
    target.key = target.product + ":" + target.itemId;
    if (target.display.find(':') == std::string::npos &&
        allByKey.count(target.key) == 0) {
      const auto bareIt = keysByBareId.find(target.itemId);
      if (bareIt != keysByBareId.end() && bareIt->second.size() == 1) {
        target.key = bareIt->second.front();
        target.product = target.key.substr(0, target.key.find(':'));
      } else if (bareIt != keysByBareId.end() && bareIt->second.size() > 1) {
        appendDiagnostic(
            "graph_expand_ref_ambiguous", target.itemId,
            "A bare relation ref matched multiple configured products; canonical same-product resolution was retained.");
      }
    }
    return target;
  };

  struct EdgeCandidate {
    std::string from;
    std::string to;
    std::string kind;
    std::string source;
  };
  std::map<std::string, Json::Value> candidateNodes;
  std::vector<EdgeCandidate> candidateEdges;
  std::set<std::tuple<std::string, std::string, std::string, std::string>>
      candidateEdgeKeys;
  std::set<std::tuple<std::string, std::string, std::string, std::string>>
      missingRefKeys;
  std::set<std::tuple<std::string, std::string, std::string>> invalidRefKeys;
  size_t filteredNeighborCount = 0;

  auto appendInvalidRef = [&](const std::string& source,
                              const std::string& kind,
                              const RefTarget& target) {
    const auto key = std::make_tuple(source, kind, target.display);
    if (!invalidRefKeys.insert(key).second) {
      return;
    }
    Json::Value invalid(Json::objectValue);
    invalid["source"] = source;
    invalid["kind"] = kind;
    invalid["ref"] = target.display;
    response["invalid_refs"].append(invalid);
    appendDiagnostic("graph_expand_invalid_ref", source,
                     "A selected anchor relation contains an invalid item ref.");
  };
  auto appendMissingRef = [&](const std::string& source,
                              const std::string& kind,
                              const RefTarget& target) {
    const auto key = std::make_tuple(target.key, kind, source, target.display);
    if (!missingRefKeys.insert(key).second) {
      return;
    }
    Json::Value missing(Json::objectValue);
    missing["id"] = target.key;
    missing["ref"] = target.display;
    missing["source"] = source;
    missing["kind"] = kind;
    response["missing_nodes"].append(missing);
    appendDiagnostic("graph_expand_missing_ref", target.key,
                     "A selected anchor relation points to a missing item.");
  };
  auto appendEdgeCandidate = [&](const std::string& from,
                                 const std::string& to,
                                 const std::string& kind,
                                 const std::string& source) {
    const auto edgeKey = std::make_tuple(from, to, kind, source);
    if (candidateEdgeKeys.insert(edgeKey).second) {
      candidateEdges.push_back({from, to, kind, source});
    }
  };
  auto appendNeighbor = [&](const RefTarget& target,
                            const std::string& source,
                            const std::string& kind,
                            const std::string& from,
                            const std::string& to,
                            const bool reportInvalid) {
    if (!target.valid) {
      if (reportInvalid) {
        appendInvalidRef(source, kind, target);
      }
      return;
    }
    if (selectedProductSet.count(target.product) == 0) {
      appendDiagnostic(
          "graph_expand_neighbor_out_of_scope", target.key,
          "A relation target is outside the configured product scope and was not expanded.");
      return;
    }
    const auto targetIt = allByKey.find(target.key);
    if (targetIt == allByKey.end()) {
      if (scanTruncated) {
        appendDiagnostic(
            "graph_expand_ref_unresolved_in_bounded_scan", target.key,
            "A relation target was not observed before the bounded scan stopped; it is not reported as missing.");
        return;
      }
      appendMissingRef(source, kind, target);
      Json::Value node(Json::objectValue);
      node["canonical_node_key"] = target.key;
      node["id"] = target.key;
      node["item_id"] = target.itemId;
      node["product"] = target.product;
      node["label"] = target.display;
      node["kind"] = "Missing";
      node["state"] = "unresolved";
      node["missing"] = true;
      if (target.key != *rootKey) {
        candidateNodes[target.key] = node;
      }
      appendEdgeCandidate(from, to, kind, source);
      return;
    }
    if (matchingKeys.count(target.key) == 0) {
      ++filteredNeighborCount;
      appendDiagnostic(
          "graph_expand_neighbor_filtered", target.key,
          "A one-hop relation target exists but is excluded by the active q/state/type filters.");
      return;
    }
    if (target.key != *rootKey) {
      candidateNodes[target.key] = makeItemNode(targetIt->second);
    }
    if (targetIt->second.get("duplicate_count", 1U).asUInt64() > 1) {
      appendDiagnostic(
          "graph_expand_duplicate_id", target.key,
          "A relation target has duplicate records; the canonical primary record was used.");
    }
    appendEdgeCandidate(from, to, kind, source);
  };

  const auto rootProductName = rootItem["product"].asString();
  auto appendRootDeclaredRef = [&](const Json::Value& rawRef,
                                   const std::string& kind,
                                   const bool targetToRoot) {
    const auto target = resolveRef(rawRef.asString(), rootProductName);
    appendNeighbor(target, *rootKey, kind,
                   targetToRoot ? target.key : *rootKey,
                   targetToRoot ? *rootKey : target.key, true);
  };

  switch (expansion) {
    case GraphExpansionKind::Inbound:
      for (const auto& ref : rootItem["links"]["blocked_by"]) {
        appendRootDeclaredRef(ref, "blocked_by", true);
      }
      for (const auto& [sourceKey, sourceItem] : allByKey) {
        for (const auto& ref : sourceItem["links"]["blocks"]) {
          const auto target =
              resolveRef(ref.asString(), sourceItem["product"].asString());
          if (target.valid && target.key == *rootKey) {
            RefTarget sourceTarget;
            sourceTarget.product = sourceItem["product"].asString();
            sourceTarget.itemId = sourceItem["id"].asString();
            sourceTarget.key = sourceKey;
            sourceTarget.display = sourceKey;
            sourceTarget.valid = true;
            appendNeighbor(sourceTarget, sourceKey, "blocks", sourceKey,
                           *rootKey, false);
          }
        }
      }
      break;
    case GraphExpansionKind::Outbound:
      for (const auto& ref : rootItem["links"]["blocks"]) {
        appendRootDeclaredRef(ref, "blocks", false);
      }
      for (const auto& [sourceKey, sourceItem] : allByKey) {
        for (const auto& ref : sourceItem["links"]["blocked_by"]) {
          const auto target =
              resolveRef(ref.asString(), sourceItem["product"].asString());
          if (target.valid && target.key == *rootKey) {
            RefTarget sourceTarget;
            sourceTarget.product = sourceItem["product"].asString();
            sourceTarget.itemId = sourceItem["id"].asString();
            sourceTarget.key = sourceKey;
            sourceTarget.display = sourceKey;
            sourceTarget.valid = true;
            appendNeighbor(sourceTarget, sourceKey, "blocked_by", *rootKey,
                           sourceKey, false);
          }
        }
      }
      break;
    case GraphExpansionKind::Children:
      for (const auto& [sourceKey, sourceItem] : allByKey) {
        const auto parentRef = sourceItem["parent"].asString();
        if (parentRef.empty()) {
          continue;
        }
        const auto target =
            resolveRef(parentRef, sourceItem["product"].asString());
        if (target.valid && target.key == *rootKey) {
          RefTarget childTarget;
          childTarget.product = sourceItem["product"].asString();
          childTarget.itemId = sourceItem["id"].asString();
          childTarget.key = sourceKey;
          childTarget.display = sourceKey;
          childTarget.valid = true;
          appendNeighbor(childTarget, sourceKey, "parent", *rootKey,
                         sourceKey, false);
        }
      }
      break;
    case GraphExpansionKind::Related:
      for (const auto& ref : rootItem["links"]["relates"]) {
        appendRootDeclaredRef(ref, "relates", false);
      }
      for (const auto& [sourceKey, sourceItem] : allByKey) {
        if (sourceKey == *rootKey) {
          continue;
        }
        for (const auto& ref : sourceItem["links"]["relates"]) {
          const auto target =
              resolveRef(ref.asString(), sourceItem["product"].asString());
          if (target.valid && target.key == *rootKey) {
            RefTarget sourceTarget;
            sourceTarget.product = sourceItem["product"].asString();
            sourceTarget.itemId = sourceItem["id"].asString();
            sourceTarget.key = sourceKey;
            sourceTarget.display = sourceKey;
            sourceTarget.valid = true;
            appendNeighbor(sourceTarget, sourceKey, "relates", sourceKey,
                           *rootKey, false);
          }
        }
      }
      break;
  }

  response["filtered_neighbor_count"] =
      static_cast<Json::UInt64>(filteredNeighborCount);
  response["neighbor_candidate_count"] =
      static_cast<Json::UInt64>(candidateNodes.size());

  size_t hiddenNodeCount = 0;
  size_t hiddenEdgeCount = 0;
  std::set<std::string> visibleKeys;
  if (caps.maxTotalNodes > 0) {
    visibleKeys.insert(*rootKey);
  } else {
    ++hiddenNodeCount;
    response["truncated"] = true;
    appendDiagnostic("graph_expand_node_limit_truncated", "graph",
                     "The node cap excluded the anchor and all one-hop nodes.");
  }

  const size_t nodeSlots = caps.maxTotalNodes > visibleKeys.size()
                               ? caps.maxTotalNodes - visibleKeys.size()
                               : 0;
  const size_t visibleNeighborLimit =
      std::min({candidateNodes.size(), caps.maxChildrenPerNode, nodeSlots});
  size_t visibleNeighborCount = 0;
  for (const auto& [key, _] : candidateNodes) {
    if (visibleNeighborCount >= visibleNeighborLimit) {
      break;
    }
    visibleKeys.insert(key);
    ++visibleNeighborCount;
  }
  hiddenNodeCount += candidateNodes.size() - visibleNeighborCount;
  if (candidateNodes.size() > caps.maxChildrenPerNode) {
    response["truncated"] = true;
    appendDiagnostic(
        "graph_expand_children_truncated", *rootKey,
        "The per-node neighbor cap hid additional one-hop nodes.");
  }
  if (candidateNodes.size() > nodeSlots) {
    response["truncated"] = true;
    appendDiagnostic("graph_expand_node_limit_truncated", "graph",
                     "The total node cap hid additional one-hop nodes.");
  }

  std::map<std::string, Json::Value> visibleNodes;
  if (visibleKeys.count(*rootKey) > 0) {
    visibleNodes[*rootKey] = makeItemNode(rootItem);
  }
  for (const auto& [key, node] : candidateNodes) {
    if (visibleKeys.count(key) > 0) {
      visibleNodes[key] = node;
    }
  }
  for (const auto& [_, node] : visibleNodes) {
    response["nodes"].append(node);
  }

  std::sort(candidateEdges.begin(), candidateEdges.end(),
            [](const EdgeCandidate& left, const EdgeCandidate& right) {
              return std::tie(left.from, left.to, left.kind, left.source) <
                     std::tie(right.from, right.to, right.kind, right.source);
            });
  std::vector<EdgeCandidate> endpointVisibleEdges;
  for (const auto& edge : candidateEdges) {
    if (visibleKeys.count(edge.from) == 0 || visibleKeys.count(edge.to) == 0) {
      ++hiddenEdgeCount;
      continue;
    }
    endpointVisibleEdges.push_back(edge);
  }
  const size_t visibleEdgeLimit =
      std::min(endpointVisibleEdges.size(), caps.maxTotalEdges);
  for (size_t index = 0; index < visibleEdgeLimit; ++index) {
    const auto& candidate = endpointVisibleEdges[index];
    Json::Value edge(Json::objectValue);
    edge["from"] = candidate.from;
    edge["to"] = candidate.to;
    edge["kind"] = candidate.kind;
    edge["source"] = candidate.source;
    edge["depth"] = Json::UInt64{1};
    edge["direction"] = candidate.kind == "relates"
                            ? "non_directional_declaration"
                            : (candidate.kind == "parent"
                                   ? "parent_to_child"
                                   : "blocker_to_blocked");
    response["edges"].append(edge);
  }
  hiddenEdgeCount += endpointVisibleEdges.size() - visibleEdgeLimit;
  if (hiddenEdgeCount > 0) {
    response["truncated"] = true;
    appendDiagnostic("graph_expand_edge_limit_truncated", "graph",
                     "Node or edge caps hid additional one-hop edges.");
  }
  response["neighbor_count"] =
      static_cast<Json::UInt64>(visibleNeighborCount);
  response["hidden_node_count"] =
      static_cast<Json::UInt64>(hiddenNodeCount);
  response["hidden_edge_count"] =
      static_cast<Json::UInt64>(hiddenEdgeCount);
  return finalize();
}

Json::Value BacklogWebviewService::BuildWorkOrderTimeline(const ItemQueryOptions& options,
                                                          const std::string& itemId,
                                                          const std::string& topic) {
  Json::Value response(Json::objectValue);
  response["events"] = Json::arrayValue;
  response["read_only"] = true;

  auto items = QueryItems(options);
  if (items.isMember("error")) {
    return items;
  }

  for (const auto& item : items["items"]) {
    if (!itemId.empty() && item["id"].asString() != itemId) {
      continue;
    }
    if (!topic.empty() && !ItemMatchesTopic(item, topic)) {
      continue;
    }
    auto detail = GetItem(item["product"].asString(), item["id"].asString());
    if (detail.isMember("error")) {
      continue;
    }
    const auto fullItem = detail["item"];
    auto lines = ExtractWorklogLines(fullItem.get("content", "").asString());
    if (lines.empty()) {
      Json::Value event(Json::objectValue);
      event["timestamp"] = item["updated"].asString();
      event["agent"] = "unknown";
      event["kind"] = "item-snapshot";
      event["item_id"] = item["id"].asString();
      event["product"] = item["product"].asString();
      event["state"] = item["state"].asString();
      event["text"] = "No worklog events recorded";
      response["events"].append(event);
      continue;
    }
    for (const auto& line : lines) {
      Json::Value event(Json::objectValue);
      event["timestamp"] = ExtractTimestamp(line);
      event["agent"] = ExtractAgent(line);
      event["kind"] = InferEventKind(line);
      event["item_id"] = item["id"].asString();
      event["product"] = item["product"].asString();
      event["state"] = item["state"].asString();
      event["text"] = line;
      response["events"].append(event);
    }
  }
  return response;
}

Json::Value BacklogWebviewService::BuildAgentRunBoard(const ItemQueryOptions& options,
                                                      const std::string& agent,
                                                      const std::string& runState,
                                                      size_t staleDays) {
  Json::Value response(Json::objectValue);
  response["runs"] = Json::arrayValue;
  response["groups"] = Json::objectValue;
  response["read_only"] = true;
  response["stale_days"] = static_cast<Json::UInt64>(staleDays);

  auto timeline = BuildWorkOrderTimeline(options);
  if (timeline.isMember("error")) {
    return timeline;
  }

  std::unordered_map<std::string, Json::Value> latestByRun;
  for (const auto& event : timeline["events"]) {
    const auto eventAgent = event["agent"].asString();
    if (!agent.empty() && !JsonStringContains(event["agent"], agent)) {
      continue;
    }
    const auto key = event["product"].asString() + ":" + event["item_id"].asString() + ":" + eventAgent;
    latestByRun[key] = event;
  }

  for (const auto& [key, event] : latestByRun) {
    Json::Value run(Json::objectValue);
    run["run_id"] = key;
    run["product"] = event["product"].asString();
    run["item_id"] = event["item_id"].asString();
    run["agent"] = event["agent"].asString();
    run["latest_event"] = event;

    Json::Value item(Json::objectValue);
    item["state"] = event["state"].asString();
    const auto inferred = InferRunState(item, event["kind"].asString());
    if (!runState.empty() && !JsonStringContains(Json::Value(inferred), runState)) {
      continue;
    }
    run["state"] = inferred;
    run["evidence_links"] = Json::arrayValue;
    if (event["kind"].asString() == "artifact") {
      run["evidence_links"].append(event["text"].asString());
    }
    response["runs"].append(run);
    response["groups"][inferred].append(run);
  }

  response["total"] = static_cast<Json::UInt64>(response["runs"].size());
  return response;
}

std::string BacklogWebviewService::RenderTreePartial(
    const ItemQueryOptions& options) {
  const auto tree = BuildTree(options);
  if (tree.isMember("error")) {
    return RenderErrorPartial(tree["error"].asString());
  }
  if (tree["roots"].empty()) {
    return RenderAssignmentFilteredEmptyState(
        options, "No items for the current filters.");
  }

  std::string html = "<ul>";
  for (const auto& root : tree["roots"]) {
    html += RenderTreeNodePartial(root, 0);
  }
  html += "</ul>";
  return html;
}

std::string BacklogWebviewService::RenderKanbanPartial(
    const ItemQueryOptions& options) {
  const auto kanban = BuildKanban(options);
  if (kanban.isMember("error")) {
    return RenderErrorPartial(kanban["error"].asString());
  }

  const std::vector<std::string> lanes = {"Backlog", "Doing", "Blocked",
                                           "Review", "Done"};
  const bool hasItems = std::any_of(
      lanes.begin(), lanes.end(), [&](const std::string& lane) {
        return !kanban["lanes"][lane].empty();
      });
  if (!hasItems && HasAssignmentFilters(options)) {
    return RenderAssignmentFilteredEmptyState(options, "No items");
  }
  std::string html;
  for (const auto& lane : lanes) {
    html += "<div class=\"lane\"><strong>" + HtmlEscape(lane) +
            "</strong><div class=\"lane-items\" role=\"listbox\" aria-label=\"" +
            HtmlEscape(lane + " items") + "\">";
    const auto& items = kanban["lanes"][lane];
    if (items.empty()) {
      html += "<div class=\"muted\">No items</div>";
    } else {
      for (const auto& item : items) {
        html += RenderItemCardPartial(item);
      }
    }
    html += "</div></div>";
  }
  return html;
}

std::string BacklogWebviewService::RenderReviewPartial(
    const ItemQueryOptions& options) {
  const auto inbox = BuildReviewInbox(options);
  if (inbox.isMember("error")) {
    return RenderErrorPartial(inbox["error"].asString());
  }

  const std::vector<std::string> lanes = {
      "Needs Review", "Done Candidate", "False Done Suspect", "Evidence Gap",
      "Blocked/Dirty", "Stale/Drift", "Ready Frontier"};
  const bool hasBundles = std::any_of(
      lanes.begin(), lanes.end(), [&](const std::string& lane) {
        return !inbox["lanes"][lane].empty();
      });
  if (!hasBundles && HasAssignmentFilters(options)) {
    return RenderAssignmentFilteredEmptyState(
        options, "No review queues for the current filters.");
  }
  std::string html;
  for (const auto& lane : lanes) {
    const auto& bundles = inbox["lanes"][lane];
    html += "<div class=\"review-lane\"><strong>" + HtmlEscape(lane) +
            "</strong><div class=\"muted\">" +
            std::to_string(bundles.size()) +
            " item(s)</div><div class=\"review-lane-items\" role=\"listbox\" aria-label=\"" +
            HtmlEscape(lane + " items") + "\">";
    if (bundles.empty()) {
      html += "<div class=\"muted\">No items</div>";
    } else {
      for (const auto& bundle : bundles) {
        html += RenderReviewBundlePartial(bundle);
      }
    }
    html += "</div></div>";
  }
  return html.empty() ? "<div class=\"muted\">No review queues for the current filters.</div>"
                      : html;
}

std::string BacklogWebviewService::RenderHandoffReadinessPartial(
    const ItemQueryOptions& options) {
  const auto inspector = BuildHandoffReadinessInspector(options);
  if (inspector.isMember("error")) {
    return RenderErrorPartial(inspector["error"].asString());
  }

  std::string html =
      "<section class=\"handoff-readiness-view\" data-navigation-model=\"handoff-readiness\">";
  html += "<div class=\"detail-facts\">" +
          RenderDetailFact("Safe candidates",
                           std::to_string(inspector.get("safe_candidate_count", 0U).asUInt64())) +
          RenderDetailFact("Blocked",
                           std::to_string(inspector.get("blocked_count", 0U).asUInt64())) +
          RenderDetailFact("Gaps",
                           std::to_string(inspector.get("gap_count", 0U).asUInt64())) +
          RenderDetailFact("Dispatch boundary", "KOA / Ark Console") +
          "</div>";
  if (inspector["rows"].empty()) {
    html += "<div class=\"muted\">" +
            HtmlEscape(inspector.get("empty_state", "No handoff rows.").asString()) +
            "</div>";
  } else {
    html += "<div class=\"handoff-readiness-list\" role=\"listbox\" aria-label=\"Handoff readiness candidates\">";
    for (const auto& row : inspector["rows"]) {
      html += RenderHandoffReadinessRow(row);
    }
    html += "</div>";
  }
  if (!inspector["diagnostics"].empty()) {
    html += "<section class=\"handoff-diagnostics\"><h4>Handoff gaps</h4>" +
            RenderHandoffIssueList(inspector["diagnostics"], "No diagnostics") +
            "</section>";
  }
  html += "</section>";
  return html;
}

std::string BacklogWebviewService::RenderRoadmapPartial(
    const ItemQueryOptions& options) {
  const auto roadmap = BuildVersionGoalLedger(options);
  if (roadmap.isMember("error")) {
    return RenderErrorPartial(roadmap["error"].asString());
  }

  std::string html =
      "<section class=\"roadmap-view\" data-navigation-model=\"version-goal-ledger\">";
  html += "<div class=\"detail-facts\">";
  for (const auto& status : VersionGoalStatuses()) {
    html += RenderDetailFact(
        status, std::to_string(
                    roadmap["status_counts"].get(status, 0U).asUInt64()));
  }
  html += "</div>";
  for (const auto& sliceName : {"current", "next", "future"}) {
    const auto& goals = roadmap["slices"][sliceName];
    html += "<section class=\"roadmap-slice\" data-roadmap-slice=\"" +
            std::string(sliceName) + "\"><h4>" +
            HtmlEscape(std::string(1, static_cast<char>(std::toupper(sliceName[0]))) +
                       std::string(sliceName).substr(1)) +
            "</h4>";
    if (goals.empty()) {
      html += "<div class=\"muted\">No " + std::string(sliceName) +
              " roadmap goals for this scope.</div>";
    } else {
      for (const auto& goal : goals) {
        html += RenderVersionGoalCard(goal);
      }
    }
    html += "</section>";
  }
  if (!roadmap["diagnostics"].empty()) {
    html += "<section class=\"roadmap-diagnostics\"><h4>Roadmap gaps</h4>" +
            RenderDiagnosticList(roadmap["diagnostics"]) + "</section>";
  }
  if (roadmap["goals"].empty()) {
    html += "<div class=\"muted\">" +
            HtmlEscape(roadmap.get("empty_state", "No roadmap goals.").asString()) +
            "</div>";
  }
  html += "</section>";
  return html;
}

std::string BacklogWebviewService::RenderDecisionDebtPartial(
    const ItemQueryOptions& options) {
  const auto radar = BuildDecisionDebtRadar(options);
  if (radar.isMember("error")) {
    return RenderErrorPartial(radar["error"].asString());
  }

  std::string html =
      "<section class=\"decision-radar-view\" data-navigation-model=\"decision-debt-radar\">";
  html += "<div class=\"detail-facts\">";
  for (const auto& category : DecisionRadarCategories()) {
    html += RenderDetailFact(
        category,
        std::to_string(
            radar["category_counts"].get(category, 0U).asUInt64()));
  }
  html += "</div>";
  if (radar["rows"].empty()) {
    html += "<div class=\"muted\">" +
            HtmlEscape(radar.get("empty_state", "No ADR radar rows.").asString()) +
            "</div>";
  } else {
    for (const auto& row : radar["rows"]) {
      html += RenderDecisionRadarRow(row);
    }
  }
  if (!radar["diagnostics"].empty()) {
    html += "<section class=\"decision-radar-diagnostics\"><h4>Decision radar gaps</h4>" +
            RenderDiagnosticList(radar["diagnostics"]) + "</section>";
  }
  html += "</section>";
  return html;
}

std::string BacklogWebviewService::RenderContextPartial(
    const ItemQueryOptions& options) {
  const auto items = QueryItems(options);
  if (items.isMember("error")) {
    return RenderErrorPartial(items["error"].asString());
  }

  std::map<std::string, size_t> counts;
  std::string cards;
  for (const auto& item : items["items"]) {
    const auto type = item.get("type", "").asString();
    if (type != "ADR" && type != "Topic" && type != "Workset") {
      continue;
    }
    ++counts[type];
    cards += RenderItemCardPartial(item);
  }

  std::string html = "<div id=\"context-summary\" class=\"muted\" style=\"margin-bottom:8px;\">ADR: " +
                     std::to_string(counts["ADR"]) + " | Topic: " +
                     std::to_string(counts["Topic"]) + " | Workset: " +
                     std::to_string(counts["Workset"]) + "</div>";
  html += cards.empty()
              ? "<div class=\"muted\">No context items</div>"
              : "<div class=\"context-items\" role=\"listbox\" aria-label=\"Context items\">" + cards + "</div>";
  return html;
}

std::string BacklogWebviewService::RenderFiltersPartial(
    const ItemQueryOptions& options) {
  const auto products = ListProducts();
  const std::vector<std::string> states = {"Proposed", "Ready", "InProgress",
                                           "Blocked", "Review", "Done",
                                           "Dropped"};
  const std::vector<std::string> types = {"Theme", "Initiative", "Epic", "Feature",
                                          "UserStory", "Task", "SubTask", "Bug",
                                          "Issue", "ADR", "Topic",
                                          "Workset"};
  const bool allProducts =
      options.products.empty() || ContainsToken(options.products, "all");

  std::string html =
      "<div class=\"filter-group\"><div class=\"filter-group-title\">Products</div><div class=\"filters\">";
  html += RenderCheckbox("product", "all", allProducts);
  for (const auto& product : products) {
    const auto value = product.asString();
    html += RenderCheckbox("product", value,
                           !allProducts && ContainsToken(options.products, value));
  }
  html += "</div></div><div class=\"filter-group\"><div class=\"filter-group-title\">States</div><div class=\"filters\">";
  for (const auto& state : states) {
    html += RenderCheckbox("state", state,
                           options.states.empty() ||
                               ContainsToken(options.states, state));
  }
  html += "</div></div><div class=\"filter-group\"><div class=\"filter-group-title\">Types</div><div class=\"filters\">";
  for (const auto& type : types) {
    html += RenderCheckbox("type", type,
                           options.types.empty() ||
                               ContainsToken(options.types, type));
  }
  html +=
      "</div></div><div class=\"filter-group assignment-filter\"><div "
      "class=\"filter-group-title\">Assignment</div><div "
      "class=\"assignment-filter-fields\"><label "
      "class=\"assignment-filter-field\" for=\"assignee-filter\"><span>"
      "Assignee</span><input id=\"assignee-filter\" name=\"assignee\" "
      "type=\"text\" autocomplete=\"off\" value=\"" +
      HtmlEscape(JoinStrings(options.assignees, ",")) +
      "\" aria-describedby=\"assignment-filter-help\" /></label><label "
      "class=\"assignment-filter-field\" for=\"reviewer-filter\"><span>"
      "Reviewer</span><input id=\"reviewer-filter\" name=\"reviewer\" "
      "type=\"text\" autocomplete=\"off\" value=\"" +
      HtmlEscape(JoinStrings(options.reviewers, ",")) +
      "\" aria-describedby=\"assignment-filter-help\" /></label></div>"
      "<div id=\"assignment-filter-help\" class=\"muted\">Aliases are "
      "repo-visible, exact, and comma-separated.</div><fieldset "
      "id=\"assignment-case-filters\" class=\"assignment-case-filters\">"
      "<legend class=\"filter-group-title\">Assignment cases</legend><div "
      "class=\"filters\">";
  const std::vector<std::pair<std::string, std::string>> assignmentCases = {
      {"missing_assignee", "Missing assignee"},
      {"missing_bug_reviewer", "Missing Bug reviewer"},
      {"assigned_to_koa", "Assigned to KOA"},
      {"needs_review_by_koa", "Needs review by KOA"}};
  for (const auto& [value, label] : assignmentCases) {
    html += "<label class=\"assignment-case\"><input type=\"checkbox\" "
            "name=\"assignment_case\" value=\"" +
            HtmlEscape(value) + "\" " +
            (ContainsToken(options.assignmentCases, value) ? "checked" : "") +
            " /> " + HtmlEscape(label) + "</label>";
  }
  html +=
      "</div></fieldset><div class=\"assignment-filter-actions\"><button "
      "id=\"clear-assignment-filters\" class=\"btn\" type=\"button\" "
      "data-clear-assignment-filters " +
      std::string(HasAssignmentFilters(options) ? "" : "disabled") +
      ">Clear assignment filters</button></div></div>";
  return html;
}

std::string BacklogWebviewService::RenderItemPartial(const std::string& product,
                                                     const std::string& id) {
  const auto detail = GetEvidenceDetail(product.empty() ? "all" : product, id);
  if (detail.isMember("error")) {
    return RenderErrorPartial(detail["error"].asString());
  }

  const auto& item = detail["item"];
  const auto& assignment = item["assignment"];
  const auto assignee = assignment.get("assignee", "").asString();
  const auto reviewer = assignment.get("reviewer", "").asString();
  const auto ownerSource = assignment.get("owner_source", "").asString();
  const auto reviewerSource = assignment.get("reviewer_source", "").asString();
  const auto reviewSections = ExtractReviewSections(item.get("content", "").asString());
  ItemQueryOptions navigationOptions;
  const auto itemProduct = item.get("product", "").asString();
  if (!itemProduct.empty()) {
    navigationOptions.products = {itemProduct};
  }
  navigationOptions.limit = 2000;
  GraphQueryCaps focusGraphCaps;
  focusGraphCaps.maxDepth = 1;
  focusGraphCaps.maxChildrenPerNode = 10;
  focusGraphCaps.maxTotalNodes = 24;
  focusGraphCaps.maxTotalEdges = 32;
  const auto productMapNavigation = BuildProductMapNavigation(navigationOptions);
  const auto focusGraph = BuildDependencyGraph(
      navigationOptions, item.get("id", "").asString(),
      item.get("topic", "").asString(), focusGraphCaps, std::nullopt,
      itemProduct);
  Json::Value decisionRadar(Json::objectValue);
  if (item.get("type", "").asString() != "ADR") {
    decisionRadar = BuildDecisionDebtRadar(navigationOptions);
  }

  std::string html = "<section class=\"detail-shell\" data-item-title=\"" +
                     HtmlEscape(item.get("title", item.get("id", "")).asString()) + "\">";
  html += "<section class=\"panel detail-header\"><div class=\"detail-title-row\"><h3 style=\"margin:0;\">" +
          HtmlEscape(item.get("title", item.get("id", "")).asString()) +
          "</h3><span class=\"pill\"><code>" +
          HtmlEscape(item.get("id", "").asString()) +
          "</code></span></div><div class=\"muted\">" +
          HtmlEscape(ItemMetaText(item)) + "</div><div class=\"detail-facts\">" +
          RenderDetailFact("Product", item.get("product", "").asString().empty()
                                          ? "all"
                                          : item.get("product", "").asString()) +
          RenderDetailFact("Type", item.get("type", "").asString()) +
          RenderDetailFact("State", item.get("state", "").asString()) +
          RenderDetailFact("Priority", item.get("priority", "").asString().empty()
                                           ? "Unspecified"
                                           : item.get("priority", "").asString()) +
          RenderDetailFact("Updated", item.get("updated", "").asString().empty()
                                          ? "Unknown"
                                          : item.get("updated", "").asString()) +
          RenderAssignmentDetailFact("Assignee", assignee, ownerSource,
                                     "Unassigned") +
          RenderAssignmentDetailFact(
              "Reviewer", reviewer, reviewerSource,
              item.get("type", "").asString() == "Bug" ? "Missing"
                                                          : "Not assigned") +
          "</div></section>";

  if (!productMapNavigation.isMember("error")) {
    if (item.get("type", "").asString() == "ADR") {
      html += RenderAdrLifecyclePartial(item, productMapNavigation);
    } else {
      html += RenderProductMapItemNavigationPartial(
          item, productMapNavigation,
          decisionRadar.isMember("error") ? Json::Value(Json::nullValue)
                                          : decisionRadar);
      if (item.get("type", "").asString() == "Feature") {
        const auto featureEvolution = BuildFeatureEvolutionTimeline(
            navigationOptions, itemProduct, item.get("id", "").asString());
        if (!featureEvolution.isMember("error")) {
          html += RenderFeatureEvolutionTimelinePartial(featureEvolution);
        }
      }
    }
  }

  html += RenderFocusGraphSummaryPartial(item, focusGraph);

  html += "<section class=\"panel detail-section\"><h4>Gate status</h4><div class=\"review-grid\">" +
          RenderGateStatusCard(item["gate_status"]["ready"]) +
          RenderGateStatusCard(item["gate_status"]["review"]) +
          RenderGateStatusCard(item["gate_status"]["done"]) +
          "</div></section>";

  html += "<section class=\"panel detail-section\"><h4>Evidence</h4>" +
          RenderEvidenceSummaryPartial(detail["evidence"]) + "</section>";

  html += RenderReviewDecisionHistoryPartial(detail["review_decision_history"]);

  if (!reviewSections.empty()) {
    html += "<div class=\"detail-sections\">";
    for (const auto& section : reviewSections) {
      html += RenderSectionPanel(section);
    }
    html += "</div>";
  }

  html += "<section class=\"panel detail-section\"><h4>Timeline</h4>";
  if (detail["worklog_events"].empty()) {
    html += "<div class=\"muted\">No worklog events</div>";
  } else {
    for (const auto& event : detail["worklog_events"]) {
      html += "<div class=\"card\"><div><code>" +
              HtmlEscape(event.get("timestamp", "").asString()) +
              "</code> " + RenderPill(event.get("kind", "worklog").asString()) +
              "</div><div>" + HtmlEscape(event.get("text", "").asString()) +
              "</div><div class=\"muted\">" +
              HtmlEscape(event.get("agent", "unknown").asString()) +
              "</div></div>";
    }
  }
  html += "</section>";

  std::vector<std::pair<std::string, std::string>> metadataRows = {
      {"Area", item.get("area", "").asString()},
      {"Iteration", item.get("iteration", "").asString()},
      {"Parent", item.get("parent", "").asString()},
      {"Topic", item.get("topic", "").asString()},
      {"Created", item.get("created", "").asString()},
      {"Source kind", item.get("source_kind", "").asString()}};
  const auto metadataHtml = RenderKeyValueRows(metadataRows);

  std::vector<std::pair<std::string, std::string>> externalRows;
  for (const auto& key : item["external"].getMemberNames()) {
    if (key == "reviewer" || key == "owner_source" ||
        key == "reviewer_source") {
      continue;
    }
    const auto value = item["external"][key].asString();
    if (!IsEmptyLikeString(value)) {
      externalRows.emplace_back(key, value);
    }
  }
  const auto externalHtml = RenderKeyValueRows(externalRows);

  const auto tagsHtml = RenderPillRow(
      [&]() {
        std::vector<std::string> values;
        for (const auto& tag : item["tags"]) {
          values.push_back(tag.asString());
        }
        return values;
      }(),
      [](const std::string& value) { return RenderTextChip(value); });
  const auto decisionsHtml = RenderPillRow(
      [&]() {
        std::vector<std::string> values;
        for (const auto& decision : item["decisions"]) {
          values.push_back(decision.asString());
        }
        return values;
      }(),
      [](const std::string& value) { return RenderTextChip(value); });
  const auto relatesHtml = RenderPillRow(
      [&]() {
        std::vector<std::string> values;
        for (const auto& ref : item["links"]["relates"]) {
          values.push_back(ref.asString());
        }
        return values;
      }(),
      [&](const std::string& value) {
        return RenderReferenceChip(value, item.get("product", "").asString());
      });
  const auto blocksHtml = RenderPillRow(
      [&]() {
        std::vector<std::string> values;
        for (const auto& ref : item["links"]["blocks"]) {
          values.push_back(ref.asString());
        }
        return values;
      }(),
      [&](const std::string& value) {
        return RenderReferenceChip(value, item.get("product", "").asString());
      });
  const auto blockedByHtml = RenderPillRow(
      [&]() {
        std::vector<std::string> values;
        for (const auto& ref : item["links"]["blocked_by"]) {
          values.push_back(ref.asString());
        }
        return values;
      }(),
      [&](const std::string& value) {
        return RenderReferenceChip(value, item.get("product", "").asString());
      });

  if (!metadataHtml.empty() || !externalHtml.empty() || !tagsHtml.empty() ||
      !decisionsHtml.empty() || !relatesHtml.empty() || !blocksHtml.empty() ||
      !blockedByHtml.empty()) {
    html += "<section class=\"panel detail-section\"><h4>Metadata &amp; relations</h4><div class=\"detail-stack\">";
    if (!metadataHtml.empty()) {
      html += "<div><div class=\"detail-label\">Metadata</div>" + metadataHtml + "</div>";
    }
    if (!externalHtml.empty()) {
      html += "<div><div class=\"detail-label\">External</div>" + externalHtml + "</div>";
    }
    if (!tagsHtml.empty()) {
      html += "<div><div class=\"detail-label\">Tags</div>" + tagsHtml + "</div>";
    }
    if (!decisionsHtml.empty()) {
      html += "<div><div class=\"detail-label\">Decisions</div>" + decisionsHtml + "</div>";
    }
    if (!relatesHtml.empty()) {
      html += "<div><div class=\"detail-label\">Relates</div>" + relatesHtml + "</div>";
    }
    if (!blocksHtml.empty()) {
      html += "<div><div class=\"detail-label\">Blocks</div>" + blocksHtml + "</div>";
    }
    if (!blockedByHtml.empty()) {
      html += "<div><div class=\"detail-label\">Blocked by</div>" + blockedByHtml + "</div>";
    }
    html += "</div></section>";
  }

  html += "<details class=\"panel detail-toggle\"><summary class=\"detail-toggle-summary\"><strong>Raw markdown / full file</strong></summary><pre>" +
          HtmlEscape(item.get("content", "").asString()) + "</pre></details>";
  html += "</section>";
  return html;
}

Json::Value BacklogWebviewService::Refresh(const std::string& product) {
  Json::Value response(Json::objectValue);
  if (product.empty() || text::ToLower(product) == "all") {
    cacheByProduct.clear();
    response["refreshed"] = "all";
    return response;
  }
  if (!IsValidProductName(product)) {
    response["error"] = "Invalid product name";
    return response;
  }
  cacheByProduct.erase(product);
  response["refreshed"] = product;
  return response;
}

Json::Value BacklogWebviewService::GetWorkspaceInfo() const {
  Json::Value response(Json::objectValue);
  response["products_root"] = productsRoot.generic_string();
  response["workspace_root"] = productsRoot.parent_path().generic_string();
  return response;
}

Json::Value BacklogWebviewService::SwitchWorkspace(const std::string& inputPath) {
  Json::Value response(Json::objectValue);
  const auto trimmed = Trim(inputPath);
  if (trimmed.empty()) {
    response["error"] = "Missing workspace path";
    return response;
  }

  std::error_code ec;
  std::filesystem::path requested(trimmed);
  auto resolved = ResolveProductsPathFromInput(requested);
  if (resolved.empty()) {
    response["error"] =
        "Path does not contain a backlog products directory (expected products/ or _kano/backlog/products/)";
    return response;
  }

  const auto canonical = std::filesystem::weakly_canonical(resolved, ec);
  if (!ec && !canonical.empty()) {
    resolved = canonical;
  }

  productsRoot = resolved;
  cacheByProduct.clear();
  response["products_root"] = productsRoot.generic_string();
  response["workspace_root"] = productsRoot.parent_path().generic_string();
  response["switched"] = true;
  return response;
}

void RegisterBacklogWebviewRoutes(
    BacklogWebviewService& service,
    const std::function<void(const drogon::HttpRequestPtr&, Json::Value&)>&
        appendCommonMeta) {
  using namespace drogon;
  const auto metaAppender = appendCommonMeta;
  auto queryOptionsFromRequest = [](const HttpRequestPtr& request) {
    ItemQueryOptions options;
    const auto products = request->getParameter("products");
    const auto product = request->getParameter("product");
    if (!products.empty()) {
      options.products = SplitCsv(products);
    } else if (!product.empty()) {
      options.products = SplitCsv(product);
    }
    options.text = request->getParameter("q");
    options.states = SplitCsv(request->getParameter("state"));
    options.types = SplitCsv(request->getParameter("type"));
    options.assignees = SplitCsv(request->getParameter("assignee"));
    options.reviewers = SplitCsv(request->getParameter("reviewer"));
    options.assignmentCases =
        SplitCsv(request->getParameter("assignment_case"));
    for (auto& type : options.types) {
      type = NormalizeItemTypeName(type);
    }
    options.limit =
        ParseSizeOrDefault(request->getParameter("limit"), 200, 1000);
    options.offset =
        ParseSizeOrDefault(request->getParameter("offset"), 0, 1000000);
    return options;
  };
  auto htmlResponse = [](const std::string& html) {
    auto response = HttpResponse::newHttpResponse();
    response->setStatusCode(k200OK);
    response->setContentTypeCode(CT_TEXT_HTML);
    response->setBody(html);
    return response;
  };

  app().registerHandler(
      "/partials/tree",
      [&service, queryOptionsFromRequest, htmlResponse](
          const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        callback(htmlResponse(
            service.RenderTreePartial(queryOptionsFromRequest(request))));
      },
      {Get});

  app().registerHandler(
      "/partials/kanban",
      [&service, queryOptionsFromRequest, htmlResponse](
          const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        callback(htmlResponse(
            service.RenderKanbanPartial(queryOptionsFromRequest(request))));
      },
      {Get});

  app().registerHandler(
      "/partials/review",
      [&service, queryOptionsFromRequest, htmlResponse](
          const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        callback(htmlResponse(
            service.RenderReviewPartial(queryOptionsFromRequest(request))));
      },
      {Get});

  app().registerHandler(
      "/partials/handoff-readiness",
      [&service, queryOptionsFromRequest, htmlResponse](
          const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        callback(htmlResponse(service.RenderHandoffReadinessPartial(
            queryOptionsFromRequest(request))));
      },
      {Get});

  app().registerHandler(
      "/partials/roadmap",
      [&service, queryOptionsFromRequest, htmlResponse](
          const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        callback(htmlResponse(
            service.RenderRoadmapPartial(queryOptionsFromRequest(request))));
      },
      {Get});

  app().registerHandler(
      "/partials/decision-radar",
      [&service, queryOptionsFromRequest, htmlResponse](
          const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        callback(htmlResponse(
            service.RenderDecisionDebtPartial(queryOptionsFromRequest(request))));
      },
      {Get});

  app().registerHandler(
      "/partials/context",
      [&service, queryOptionsFromRequest, htmlResponse](
          const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        callback(htmlResponse(
            service.RenderContextPartial(queryOptionsFromRequest(request))));
      },
      {Get});

  app().registerHandler(
      "/partials/filters",
      [&service, queryOptionsFromRequest, htmlResponse](
          const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        callback(htmlResponse(
            service.RenderFiltersPartial(queryOptionsFromRequest(request))));
      },
      {Get});

  app().registerHandler(
      "/partials/item/{1}",
      [&service, htmlResponse](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback,
          const std::string& itemId) {
        auto product = request->getParameter("product");
        if (product.empty()) {
          product = request->getParameter("products");
        }
        callback(htmlResponse(service.RenderItemPartial(product, itemId)));
      },
      {Get});

  app().registerHandler(
      "/healthz",
      [metaAppender](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        Json::Value body(Json::objectValue);
        body["ok"] = true;
        body["status"] = "healthy";
        metaAppender(request, body);
        callback(HttpResponse::newHttpJsonResponse(body));
      },
      {Get});

  app().registerHandler(
      "/api/workspace/info",
      [metaAppender, &service](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        auto data = service.GetWorkspaceInfo();
        Json::Value body(Json::objectValue);
        body["ok"] = true;
        body["data"] = data;
        metaAppender(request, body);
        callback(HttpResponse::newHttpJsonResponse(body));
      },
      {Get});

  app().registerHandler(
      "/api/workspace/switch",
      [metaAppender, &service](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        const auto path = request->getParameter("path");
        auto data = service.SwitchWorkspace(path);
        Json::Value body(Json::objectValue);
        body["ok"] = !data.isMember("error");
        body["data"] = data;
        metaAppender(request, body);
        auto response = HttpResponse::newHttpJsonResponse(body);
        if (!body["ok"].asBool()) {
          response->setStatusCode(k400BadRequest);
        }
        callback(response);
      },
      {Get});

  app().registerHandler(
      "/api/products",
      [metaAppender, &service](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        Json::Value body(Json::objectValue);
        body["ok"] = true;
        body["data"] = service.ListProducts();
        metaAppender(request, body);
        callback(HttpResponse::newHttpJsonResponse(body));
      },
      {Get});

  app().registerHandler(
      "/api/refresh",
      [metaAppender, &service](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        const auto product = request->getParameter("product");
        Json::Value data = service.Refresh(product);
        Json::Value body(Json::objectValue);
        body["ok"] = !data.isMember("error");
        body["data"] = data;
        metaAppender(request, body);
        callback(HttpResponse::newHttpJsonResponse(body));
      },
      {Get});

  app().registerHandler(
      "/api/items",
      [metaAppender, &service, queryOptionsFromRequest](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        auto data = service.QueryItems(queryOptionsFromRequest(request));

        Json::Value body(Json::objectValue);
        body["ok"] = !data.isMember("error");
        body["data"] = data;
        metaAppender(request, body);

        auto response = HttpResponse::newHttpJsonResponse(body);
        if (!body["ok"].asBool()) {
          response->setStatusCode(k400BadRequest);
        }
        callback(response);
      },
      {Get});

  app().registerHandler(
      "/api/items/{1}",
      [metaAppender, &service](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback,
          const std::string& itemId) {
        auto product = request->getParameter("product");
        if (product.empty()) {
          product = request->getParameter("products");
        }
        if (product.empty()) {
          product = "all";
        }
        auto data = service.GetItem(product, itemId);
        Json::Value body(Json::objectValue);
        body["ok"] = !data.isMember("error");
        body["data"] = data;
        metaAppender(request, body);

        auto response = HttpResponse::newHttpJsonResponse(body);
        if (!body["ok"].asBool()) {
          response->setStatusCode(k404NotFound);
        }
        callback(response);
      },
      {Get});

  app().registerHandler(
      "/api/tree",
      [metaAppender, &service, queryOptionsFromRequest](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        auto data = service.BuildTree(queryOptionsFromRequest(request));
        Json::Value body(Json::objectValue);
        body["ok"] = !data.isMember("error");
        body["data"] = data;
        metaAppender(request, body);

        auto response = HttpResponse::newHttpJsonResponse(body);
        if (!body["ok"].asBool()) {
          response->setStatusCode(k400BadRequest);
        }
        callback(response);
      },
      {Get});

  app().registerHandler(
      "/api/kanban",
      [metaAppender, &service, queryOptionsFromRequest](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        auto data = service.BuildKanban(queryOptionsFromRequest(request));
        Json::Value body(Json::objectValue);
        body["ok"] = !data.isMember("error");
        body["data"] = data;
        metaAppender(request, body);

        auto response = HttpResponse::newHttpJsonResponse(body);
        if (!body["ok"].asBool()) {
          response->setStatusCode(k400BadRequest);
        }
        callback(response);
      },
      {Get});

  app().registerHandler(
      "/api/review/saved-views",
      [metaAppender, &service](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        Json::Value body(Json::objectValue);
        body["ok"] = true;
        body["data"] = service.ListSavedViews();
        metaAppender(request, body);
        callback(HttpResponse::newHttpJsonResponse(body));
      },
      {Get});

  app().registerHandler(
      "/api/review/saved-views/{1}",
      [metaAppender, &service, queryOptionsFromRequest](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback,
          const std::string& viewId) {
        auto data = service.RunSavedView(viewId, queryOptionsFromRequest(request));
        Json::Value body(Json::objectValue);
        body["ok"] = !data.isMember("error");
        body["data"] = data;
        metaAppender(request, body);
        auto response = HttpResponse::newHttpJsonResponse(body);
        if (!body["ok"].asBool()) {
          response->setStatusCode(k404NotFound);
        }
        callback(response);
      },
      {Get});

  app().registerHandler(
      "/api/review/kobql",
      [metaAppender, &service, queryOptionsFromRequest](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        auto data = service.RunKobql(request->getParameter("q"),
                                     queryOptionsFromRequest(request));
        Json::Value body(Json::objectValue);
        body["ok"] = !data.isMember("error");
        body["data"] = data;
        metaAppender(request, body);
        auto response = HttpResponse::newHttpJsonResponse(body);
        if (!body["ok"].asBool()) {
          response->setStatusCode(k400BadRequest);
        }
        callback(response);
      },
      {Get});

  app().registerHandler(
      "/api/review/command-preview",
      [metaAppender, &service, queryOptionsFromRequest](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        auto data = service.PreviewCommand(request->getParameter("q"),
                                           queryOptionsFromRequest(request));
        Json::Value body(Json::objectValue);
        body["ok"] = !data.isMember("error");
        body["data"] = data;
        metaAppender(request, body);
        auto response = HttpResponse::newHttpJsonResponse(body);
        if (!body["ok"].asBool()) {
          response->setStatusCode(k400BadRequest);
        }
        callback(response);
      },
      {Get});

  app().registerHandler(
      "/api/review/capability-route",
      [metaAppender, &service](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        auto itemId = request->getParameter("item");
        if (itemId.empty()) {
          itemId = request->getParameter("item_id");
        }
        auto product = request->getParameter("product");
        if (product.empty()) {
          product = request->getParameter("products");
        }
        auto data = service.RecommendCapabilityRoute(product, itemId);
        Json::Value body(Json::objectValue);
        body["ok"] = !data.isMember("error");
        body["data"] = data;
        metaAppender(request, body);
        auto response = HttpResponse::newHttpJsonResponse(body);
        if (!body["ok"].asBool()) {
          response->setStatusCode(k400BadRequest);
        }
        callback(response);
      },
      {Get});

  app().registerHandler(
      "/api/review/inbox",
      [metaAppender, &service, queryOptionsFromRequest](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        auto data = service.BuildReviewInbox(queryOptionsFromRequest(request));
        Json::Value body(Json::objectValue);
        body["ok"] = !data.isMember("error");
        body["data"] = data;
        metaAppender(request, body);
        auto response = HttpResponse::newHttpJsonResponse(body);
        if (!body["ok"].asBool()) {
          response->setStatusCode(k400BadRequest);
        }
        callback(response);
      },
      {Get});

  app().registerHandler(
      "/api/review/done-detector",
      [metaAppender, &service, queryOptionsFromRequest](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        auto data = service.BuildDoneCandidateDetector(queryOptionsFromRequest(request));
        Json::Value body(Json::objectValue);
        body["ok"] = !data.isMember("error");
        body["data"] = data;
        metaAppender(request, body);
        auto response = HttpResponse::newHttpJsonResponse(body);
        if (!body["ok"].asBool()) {
          response->setStatusCode(k400BadRequest);
        }
        callback(response);
      },
      {Get});

  app().registerHandler(
      "/api/review/evidence-quality",
      [metaAppender, &service, queryOptionsFromRequest](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        auto data = service.BuildEvidenceQualityView(queryOptionsFromRequest(request));
        Json::Value body(Json::objectValue);
        body["ok"] = !data.isMember("error");
        body["data"] = data;
        metaAppender(request, body);
        auto response = HttpResponse::newHttpJsonResponse(body);
        if (!body["ok"].asBool()) {
          response->setStatusCode(k400BadRequest);
        }
        callback(response);
      },
      {Get});

  app().registerHandler(
      "/api/review/handoff-readiness",
      [metaAppender, &service, queryOptionsFromRequest](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        auto data = service.BuildHandoffReadinessInspector(
            queryOptionsFromRequest(request));
        Json::Value body(Json::objectValue);
        body["ok"] = !data.isMember("error");
        body["data"] = data;
        metaAppender(request, body);
        auto response = HttpResponse::newHttpJsonResponse(body);
        if (!body["ok"].asBool()) {
          response->setStatusCode(k400BadRequest);
        }
        callback(response);
      },
      {Get});

  app().registerHandler(
      "/api/review/context-recovery",
      [metaAppender, &service, queryOptionsFromRequest](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        auto data = service.BuildContextRecoverySummary(
            request->getParameter("area"), queryOptionsFromRequest(request));
        Json::Value body(Json::objectValue);
        body["ok"] = !data.isMember("error");
        body["data"] = data;
        metaAppender(request, body);
        auto response = HttpResponse::newHttpJsonResponse(body);
        if (!body["ok"].asBool()) {
          response->setStatusCode(k400BadRequest);
        }
        callback(response);
      },
      {Get});

  app().registerHandler(
      "/api/review/product-map-navigation",
      [metaAppender, &service, queryOptionsFromRequest](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        auto data = service.BuildProductMapNavigation(queryOptionsFromRequest(request));
        Json::Value body(Json::objectValue);
        body["ok"] = !data.isMember("error");
        body["data"] = data;
        metaAppender(request, body);
        auto response = HttpResponse::newHttpJsonResponse(body);
        if (!body["ok"].asBool()) {
          response->setStatusCode(k400BadRequest);
        }
        callback(response);
      },
      {Get});

  app().registerHandler(
      "/api/review/feature-evolution",
      [metaAppender, &service, queryOptionsFromRequest](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        auto product = request->getParameter("product");
        auto featureId = request->getParameter("feature_id");
        if (featureId.empty()) {
          featureId = request->getParameter("item_id");
        }
        auto data = service.BuildFeatureEvolutionTimeline(
            queryOptionsFromRequest(request), product, featureId);
        Json::Value body(Json::objectValue);
        body["ok"] = !data.isMember("error");
        body["data"] = data;
        metaAppender(request, body);
        auto response = HttpResponse::newHttpJsonResponse(body);
        if (!body["ok"].asBool()) {
          response->setStatusCode(k400BadRequest);
        }
        callback(response);
      },
      {Get});

  app().registerHandler(
      "/api/review/roadmap",
      [metaAppender, &service, queryOptionsFromRequest](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        auto data = service.BuildVersionGoalLedger(queryOptionsFromRequest(request));
        Json::Value body(Json::objectValue);
        body["ok"] = !data.isMember("error");
        body["data"] = data;
        metaAppender(request, body);
        auto response = HttpResponse::newHttpJsonResponse(body);
        if (!body["ok"].asBool()) {
          response->setStatusCode(k400BadRequest);
        }
        callback(response);
      },
      {Get});

  app().registerHandler(
      "/api/review/decision-radar",
      [metaAppender, &service, queryOptionsFromRequest](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        auto data = service.BuildDecisionDebtRadar(queryOptionsFromRequest(request));
        Json::Value body(Json::objectValue);
        body["ok"] = !data.isMember("error");
        body["data"] = data;
        metaAppender(request, body);
        auto response = HttpResponse::newHttpJsonResponse(body);
        if (!body["ok"].asBool()) {
          response->setStatusCode(k400BadRequest);
        }
        callback(response);
      },
      {Get});

  auto reviewDecisionResponse = [metaAppender](
      const HttpRequestPtr& request,
      std::function<void(const HttpResponsePtr&)>&& callback,
      Json::Value data) {
    Json::Value body(Json::objectValue);
    body["ok"] = !data.isMember("error");
    body["data"] = data;
    metaAppender(request, body);
    auto response = HttpResponse::newHttpJsonResponse(body);
    if (!body["ok"].asBool()) {
      response->setStatusCode(k400BadRequest);
    }
    callback(response);
  };

  app().registerHandler(
      "/api/review/decision/draft",
      [reviewDecisionResponse, &service](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        const auto payload = request->getJsonObject();
        if (!payload) {
          reviewDecisionResponse(request, std::move(callback),
                                 MakeError("review_decision.invalid_json", "POST a JSON review decision draft payload"));
          return;
        }
        reviewDecisionResponse(request, std::move(callback),
                               service.SaveReviewDecisionDraft(*payload));
      },
      {Post});

  app().registerHandler(
      "/api/review/decision/draft/discard",
      [reviewDecisionResponse, &service](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        const auto payload = request->getJsonObject();
        if (!payload) {
          reviewDecisionResponse(request, std::move(callback),
                                 MakeError("review_decision.invalid_json", "POST a JSON review decision draft discard payload"));
          return;
        }
        reviewDecisionResponse(request, std::move(callback),
                               service.DiscardReviewDecisionDraft(*payload));
      },
      {Post});

  app().registerHandler(
      "/api/review/decision/submit",
      [reviewDecisionResponse, &service](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        const auto payload = request->getJsonObject();
        if (!payload) {
          reviewDecisionResponse(request, std::move(callback),
                                 MakeError("review_decision.invalid_json", "POST a JSON submitted review decision payload"));
          return;
        }
        reviewDecisionResponse(request, std::move(callback),
                               service.SubmitReviewDecision(*payload));
      },
      {Post});

  app().registerHandler(
      "/api/review/evidence/{1}",
      [metaAppender, &service](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback,
          const std::string& itemId) {
        auto product = request->getParameter("product");
        if (product.empty()) {
          product = "all";
        }
        auto data = service.GetEvidenceDetail(product, itemId);
        Json::Value body(Json::objectValue);
        body["ok"] = !data.isMember("error");
        body["data"] = data;
        metaAppender(request, body);
        auto response = HttpResponse::newHttpJsonResponse(body);
        if (!body["ok"].asBool()) {
          response->setStatusCode(k404NotFound);
        }
        callback(response);
      },
      {Get});

  app().registerHandler(
      "/api/review/topics",
      [metaAppender, &service, queryOptionsFromRequest](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        auto data = service.BuildTopicHome(request->getParameter("topic"),
                                           queryOptionsFromRequest(request));
        Json::Value body(Json::objectValue);
        body["ok"] = !data.isMember("error");
        body["data"] = data;
        metaAppender(request, body);
        auto response = HttpResponse::newHttpJsonResponse(body);
        if (!body["ok"].asBool()) {
          response->setStatusCode(k400BadRequest);
        }
        callback(response);
      },
      {Get});

  app().registerHandler(
      "/api/review/graph/expand",
      [metaAppender, &service](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        const auto rawExpansion = request->getParameter("expansion");
        Json::Value data(Json::objectValue);
        const auto expansion = ParseGraphExpansionKind(rawExpansion);
        if (Trim(rawExpansion).empty()) {
          data = MakeError(
              "graph_expand.expansion_required",
              "Pass expansion=inbound|outbound|children|related.");
        } else if (!expansion) {
          data = MakeError(
              "graph_expand.expansion_invalid",
              "Unknown expansion; expected inbound, outbound, children, or related.");
        } else {
          ItemQueryOptions options;
          const auto products = request->getParameter("products");
          const auto product = request->getParameter("product");
          options.products = SplitCsv(products.empty() ? product : products);
          options.text = request->getParameter("q");
          options.states = SplitCsv(request->getParameter("state"));
          options.types = SplitCsv(request->getParameter("type"));
          for (auto& type : options.types) {
            type = NormalizeItemTypeName(type);
          }

          GraphQueryCaps graphCaps;
          graphCaps.maxDepth = 1;
          graphCaps.maxChildrenPerNode = ParseSizeOrDefault(
              request->getParameter("max_children_per_node"),
              graphCaps.maxChildrenPerNode, 1000);
          graphCaps.maxTotalNodes = ParseSizeOrDefault(
              request->getParameter("max_total_nodes"),
              graphCaps.maxTotalNodes, 1000);
          graphCaps.maxTotalEdges = ParseSizeOrDefault(
              request->getParameter("max_total_edges"),
              graphCaps.maxTotalEdges, 1000);
          data = service.ExpandGraphNeighborhood(
              options, request->getParameter("item"),
              request->getParameter("root_product"), *expansion, graphCaps);
        }

        Json::Value body(Json::objectValue);
        body["ok"] = !data.isMember("error");
        body["data"] = data;
        metaAppender(request, body);
        auto response = HttpResponse::newHttpJsonResponse(body);
        if (!body["ok"].asBool()) {
          response->setStatusCode(k400BadRequest);
        }
        callback(response);
      },
      {Get});

  app().registerHandler(
      "/api/review/graph",
      [metaAppender, &service, queryOptionsFromRequest](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        GraphQueryCaps graphCaps;
        graphCaps.maxDepth =
            ParseSizeOrDefault(request->getParameter("max_depth"), graphCaps.maxDepth, 32);
        graphCaps.maxChildrenPerNode = ParseSizeOrDefault(
            request->getParameter("max_children_per_node"), graphCaps.maxChildrenPerNode, 1000);
        const auto nodeLimitParam = request->getParameter("max_total_nodes").empty()
                                      ? request->getParameter("node_limit")
                                      : request->getParameter("max_total_nodes");
        const auto edgeLimitParam = request->getParameter("max_total_edges").empty()
                                      ? request->getParameter("edge_limit")
                                      : request->getParameter("max_total_edges");
        graphCaps.maxTotalNodes =
            ParseSizeOrDefault(nodeLimitParam, graphCaps.maxTotalNodes, 1000);
        graphCaps.maxTotalEdges =
            ParseSizeOrDefault(edgeLimitParam, graphCaps.maxTotalEdges, 1000);
        const auto requestedMode = request->getParameter("mode");
        auto data = service.BuildDependencyGraph(
            queryOptionsFromRequest(request), request->getParameter("item"),
            request->getParameter("topic"), graphCaps,
            requestedMode.empty() ? std::nullopt
                                  : std::optional<std::string>(requestedMode),
            request->getParameter("root_product"));
        Json::Value body(Json::objectValue);
        body["ok"] = !data.isMember("error");
        body["data"] = data;
        metaAppender(request, body);
        auto response = HttpResponse::newHttpJsonResponse(body);
        if (!body["ok"].asBool()) {
          response->setStatusCode(k400BadRequest);
        }
        callback(response);
      },
      {Get});

  app().registerHandler(
      "/api/review/timeline",
      [metaAppender, &service, queryOptionsFromRequest](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        auto data = service.BuildWorkOrderTimeline(
            queryOptionsFromRequest(request), request->getParameter("item"),
            request->getParameter("topic"));
        Json::Value body(Json::objectValue);
        body["ok"] = !data.isMember("error");
        body["data"] = data;
        metaAppender(request, body);
        auto response = HttpResponse::newHttpJsonResponse(body);
        if (!body["ok"].asBool()) {
          response->setStatusCode(k400BadRequest);
        }
        callback(response);
      },
      {Get});

  app().registerHandler(
      "/api/review/runs",
      [metaAppender, &service, queryOptionsFromRequest](const HttpRequestPtr& request,
          std::function<void(const HttpResponsePtr&)>&& callback) {
        const auto staleDays =
            ParseSizeOrDefault(request->getParameter("stale_days"), 3, 365);
        auto data = service.BuildAgentRunBoard(
            queryOptionsFromRequest(request), request->getParameter("agent"),
            request->getParameter("run_state"), staleDays);
        Json::Value body(Json::objectValue);
        body["ok"] = !data.isMember("error");
        body["data"] = data;
        metaAppender(request, body);
        auto response = HttpResponse::newHttpJsonResponse(body);
        if (!body["ok"].asBool()) {
          response->setStatusCode(k400BadRequest);
        }
        callback(response);
      },
      {Get});
}

}  // namespace kano::backlog::webview
