#include "shell/bar/bar.h"

#include <cctype>
#include <cstdlib>
#include <array>
#include <fstream>
#include <map>
#include <sstream>

#include "compositors/compositor_platform.h"
#include "config/config_service.h"
#include "core/deferred_call.h"
#include "core/log.h"
#include "core/scoped_timer.h"
#include "core/timer_manager.h"
#include "core/ui_phase.h"
#include "idle/idle_inhibitor.h"
#include "ipc/ipc_arg_parse.h"
#include "ipc/ipc_service.h"
#include "render/render_context.h"
#include "render/scene/input_area.h"
#include "ui/controls/image.h"
#include "shell/bar/bar_corner_shape.h"
#include "shell/bar/bar_reserved_zone.h"
#include "shell/bar/widget.h"
#include "shell/bar/widget_gesture_defaults.h"
#include "shell/bar/widgets/plugin_widget.h"
#include "shell/bar/widgets/launcher_widget.h"
#include "shell/bar/widgets/taskbar_widget.h"
#include "shell/bar/widgets/tray_widget.h"
#include "dbus/upower/upower_service.h"
#include "dbus/mpris/mpris_service.h"
#include "dbus/mpris/mpris_art.h"
#include "dbus/bluetooth/bluetooth_service.h"
#include "system/system_monitor_service.h"
#include "notification/notification_manager.h"
#include "pipewire/pipewire_service.h"
#include "render/scene/input_area.h"
#include "system/brightness_service.h"
#include "system/app_identity.h"
#include "system/desktop_entry.h"
#include "system/weather_service.h"
#include "time/time_format.h"
#include "shell/panel/panel_manager.h"
#include "shell/tooltip/tooltip_manager.h"
#include "shell/tooltip/tooltip_placement.h"
#include "shell/wayland/layer_shell.h"
#include "shell/wayland/clipboard_service.h"
#include "i18n/i18n.h"
#include "ui/builders.h"
#include "ui/palette.h"
#include "ui/popup_parent.h"
#include "cursor-shape-v1-client-protocol.h"
#include "ui/controls/virtual_grid_view.h"
#include "ui/controls/context_menu_popup.h"
#include "ui/style.h"
#include "ui/surface_shadow.h"
#include "util/string_utils.h"
#include "wayland/wayland_connection.h"

#include <algorithm>
#include <atomic>
#include <array>
#include <cerrno>
#include <iomanip>
#include <numeric>
#include <cmath>
#include <chrono>
#include <ctime>
#include <fstream>
#include <format>
#include <linux/input-event-codes.h>
#include <optional>
#include <ranges>
#include <string_view>
#include <fcntl.h>
#include <poll.h>
#include <thread>
#include <unistd.h>
#include <unordered_set>
#include <wayland-client-core.h>
#include <wayland-client-protocol.h>

namespace {

  constexpr Logger kLog("bar");
  constexpr std::chrono::milliseconds kWorkspaceRevealDebounce{80};
  constexpr std::chrono::milliseconds kWorkspacePeekHold{450};
  constexpr std::int32_t kAutoHideTriggerPx = 3;
  constexpr float kAutoHideSlideExtraPx = 4.0F;

  // Dynamic notch geometry (logical pixels).
  constexpr float kNotchCollapsedWidth = 210.0F;
  constexpr float kNotchCollapsedHeight = 34.0F;
  constexpr float kNotchExpandedWidth = 1020.0F;
  constexpr float kNotchExpandedHeight = 330.0F;
  // Damped spring physics for notch expand/collapse (crisp bounce, ~280ms settle).
  constexpr float kNotchSpringStiffness = 170.0F;
  constexpr float kNotchSpringDampingRatio = 0.72F;
  constexpr std::chrono::milliseconds kNotchSpringDurationMs{280};
  constexpr std::chrono::milliseconds kNotchCollapseDelayMs{250};
  // Leave events within this window after expansion starts are ignored: Niri's
  // Wayland buffer-resize wl_pointer::leave must not cancel a fresh expansion.
  constexpr std::chrono::milliseconds kNotchLeaveGuardMs{350};
  // Top concave ear radius; the bottom corner radius interpolates collapsed -> expanded.
  constexpr float kNotchTopEarRadius = 12.0F;
  constexpr float kNotchBottomRadiusCollapsed = 16.0F;
  constexpr float kNotchBottomRadiusExpanded = 26.0F;

  // Phase 2 dashboard palette (rgbHex only — never rgba with hex).
  constexpr Color kNotchBg = rgbHex(0x000000);        // main notch silhouette
  constexpr Color kNotchCard = rgbHex(0x141416);      // bento cards
  constexpr Color kNotchPill = rgbHex(0x222225);      // active tab pill & hover surfaces
  constexpr Color kNotchHairline = rgbHex(0x2B2B2F);  // dividers & card borders
  constexpr Color kNotchText = rgbHex(0xFFFFFF);      // primary text & active icons
  constexpr Color kNotchTextMuted = rgbHex(0x8E8E93); // secondary text & inactive icons
  constexpr Color kNotchAccent = rgbHex(0xA6B5FF);    // accent highlight
  constexpr Color kNotchBatteryGreen = rgbHex(0x30D158);

  // Dashboard geometry (logical pixels, expanded 1020x330).
  constexpr float kNotchDashW = 1020.0F;
  constexpr float kNotchDashH = 330.0F;
  constexpr float kNotchTabX0 = 20.0F;
  constexpr float kNotchTabStep = 48.0F;
  constexpr float kNotchTabPill = 44.0F;
  constexpr float kNotchTabPillRadius = 10.0F;
  constexpr float kNotchTabGlyphSize = 20.0F;
  constexpr float kNotchTabLabelSize = 11.0F;
  constexpr float kNotchHeaderY = 14.0F;
  constexpr float kNotchHeaderH = 54.0F;
  constexpr float kNotchUtilY = 66.0F;
  constexpr float kNotchUtilH = 30.0F;
  constexpr float kNotchContentX = 18.0F;
  constexpr float kNotchContentY = 104.0F;
  constexpr float kNotchContentW = 984.0F;
  constexpr float kNotchContentH = 204.0F;
  constexpr std::size_t kNotchNavTabCount = 6; // top-row nav tabs (Home..Notes)
  constexpr std::size_t kNotchTabCount = 13;   // total tab containers (0..12)

  // ---------------------------------------------------------------------------
  // Calendar reminder JSON helpers (bar-owned calendar_reminders.json).
  // Storage: {"YYYY-MM-DD": [{"text": "...", "created_at": "ISO8601Z"}, ...]}
  // Legacy plain-string entries ("reminder") are still readable and migrated on write.
  // ---------------------------------------------------------------------------

  struct CalReminder {
    std::string text;
    std::string createdAt; // ISO 8601 UTC, empty for legacy entries
  };

  std::string escapeJson(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 2);
    for (char c : s) {
      switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
          if (static_cast<unsigned char>(c) < 0x20) {
            out += std::format("\\u{:04x}", static_cast<unsigned int>(c));
          } else {
            out += c;
          }
          break;
      }
    }
    return out;
  }

  std::string unescapeJson(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
      char c = s[i];
      if (c == '\\' && i + 1 < s.size()) {
        char n = s[++i];
        switch (n) {
          case '"': out += '"'; break;
          case '\\': out += '\\'; break;
          case '/': out += '/'; break;
          case 'b': out += '\b'; break;
          case 'f': out += '\f'; break;
          case 'n': out += '\n'; break;
          case 'r': out += '\r'; break;
          case 't': out += '\t'; break;
          case 'u':
            if (i + 6 <= s.size()) {
              unsigned int cp = 0;
              std::from_chars(s.data() + i + 1, s.data() + i + 5, cp, 16);
              i += 4;
              out += static_cast<char>(cp);
            }
            break;
          default: out += n; break;
        }
      } else {
        out += c;
      }
    }
    return out;
  }

  // Extract a JSON string literal starting at `pos` (points at opening quote).
  // Returns unescaped content and advances pos just past the closing quote.
  std::optional<std::string> extractJsonString(const std::string& s, std::size_t& pos) {
    if (pos >= s.size() || s[pos] != '"') return std::nullopt;
    ++pos;
    std::size_t start = pos;
    while (pos < s.size()) {
      char c = s[pos];
      if (c == '\\') { pos += 2; continue; }
      if (c == '"') {
        std::string raw{s.substr(start, pos - start)};
        ++pos;
        return unescapeJson(raw);
      }
      ++pos;
    }
    return std::nullopt;
  }

  // Split top-level JSON array items (content between [ and ]) on commas at depth 0.
  std::vector<std::string_view> splitJsonItems(std::string_view items) {
    std::vector<std::string_view> out;
    std::size_t start = 0;
    int depth = 0;
    bool inStr = false;
    for (std::size_t i = 0; i < items.size(); ++i) {
      char c = items[i];
      if (inStr) {
        if (c == '\\') { ++i; continue; }
        if (c == '"') inStr = false;
      } else {
        if (c == '"') { inStr = true; }
        else if (c == '{' || c == '[') { ++depth; }
        else if (c == '}' || c == ']') { if (depth > 0) --depth; }
        else if (c == ',' && depth == 0) {
          out.emplace_back(items.substr(start, i - start));
          start = i + 1;
        }
      }
    }
    out.emplace_back(items.substr(start));
    return out;
  }

  static std::string_view trimSv(std::string_view sv) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
    return sv;
  }

  CalReminder parseCalReminderItem(std::string_view item) {
    CalReminder r;
    item = trimSv(item);
    if (item.empty()) return r;
    if (item.front() == '"') {
      // Legacy plain-string entry.
      std::string str{item};
      std::size_t pos = 0;
      if (auto extracted = extractJsonString(str, pos)) r.text = *extracted;
      return r;
    }
    if (item.front() == '{') {
      std::string obj{item};
      // "text"
      std::size_t tk = obj.find("\"text\"");
      if (tk != std::string::npos) {
        std::size_t colon = obj.find(':', tk);
        std::size_t q1 = obj.find('"', colon + 1);
        if (q1 != std::string::npos) {
          std::size_t pos = q1;
          if (auto extracted = extractJsonString(obj, pos)) r.text = *extracted;
        }
      }
      // "created_at"
      std::size_t ck = obj.find("\"created_at\"");
      if (ck != std::string::npos) {
        std::size_t colon = obj.find(':', ck);
        std::size_t q1 = obj.find('"', colon + 1);
        if (q1 != std::string::npos) {
          std::size_t pos = q1;
          if (auto extracted = extractJsonString(obj, pos)) r.createdAt = *extracted;
        }
      }
    }
    return r;
  }

  std::vector<CalReminder> parseCalRemindersForDate(const std::string& content, const std::string& key) {
    std::vector<CalReminder> out;
    std::string keyPattern = "\"" + key + "\"";
    std::size_t pos = content.find(keyPattern);
    if (pos == std::string::npos) return out;
    std::size_t bracket = content.find('[', pos);
    std::size_t endBracket = content.find(']', bracket);
    if (bracket == std::string::npos || endBracket == std::string::npos || endBracket < bracket) return out;
    std::string itemsContent = content.substr(bracket + 1, endBracket - bracket - 1);
    for (std::string_view item : splitJsonItems(itemsContent)) {
      CalReminder r = parseCalReminderItem(item);
      if (!r.text.empty()) out.push_back(std::move(r));
    }
    return out;
  }

  std::map<std::string, std::vector<CalReminder>> parseAllCalReminders(const std::string& content) {
    std::map<std::string, std::vector<CalReminder>> out;
    std::size_t pos = 0;
    while ((pos = content.find('"', pos)) != std::string::npos) {
      std::size_t kend = content.find('"', pos + 1);
      if (kend == std::string::npos) break;
      std::string candidate = content.substr(pos + 1, kend - pos - 1);
      std::size_t after = content.find(':', kend + 1);
      if (after != std::string::npos && content.find('[', after) != std::string::npos &&
          candidate.size() == 10 && candidate[4] == '-' && candidate[7] == '-') {
        auto items = parseCalRemindersForDate(content, candidate);
        if (!items.empty()) out.emplace(candidate, std::move(items));
      }
      pos = kend + 1;
    }
    return out;
  }

  std::string serializeCalReminders(const std::map<std::string, std::vector<CalReminder>>& all) {
    std::string out = "{\n";
    std::size_t entryIdx = 0;
    for (const auto& [dateKey, items] : all) {
      out += std::format("  \"{}\": [", escapeJson(dateKey));
      for (std::size_t i = 0; i < items.size(); ++i) {
        out += std::format("{{\"text\": \"{}\", \"created_at\": \"{}\"}}", escapeJson(items[i].text),
                           escapeJson(items[i].createdAt));
        if (i + 1 < items.size()) out += ", ";
      }
      out += "]";
      if (entryIdx + 1 < all.size()) out += ",";
      out += "\n";
      ++entryIdx;
    }
    out += "}\n";
    return out;
  }

  std::string currentUtcIso8601() {
    auto now = std::chrono::system_clock::now();
    std::time_t nowTime = std::chrono::system_clock::to_time_t(now);
    std::tm tm = *std::gmtime(&nowTime);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
  }

  std::string formatCalReminderTimestamp(const std::string& createdAt) {
    if (createdAt.empty()) return {};
    std::tm tm = {};
    std::istringstream iss(createdAt);
    iss >> std::get_time(&tm, "%Y-%m-%dT%H:%M:%SZ");
    if (iss.fail()) return {};
    char buf[64];
    std::strftime(buf, sizeof(buf), "%b %d, %Y %H:%M", &tm);
    return buf;
  }

  std::string activeWorkspaceId(const std::vector<Workspace>& workspaces) {
    for (const auto& workspace : workspaces) {
      if (workspace.active) {
        if (!workspace.id.empty()) {
          return workspace.id;
        }
        if (!workspace.name.empty()) {
          return workspace.name;
        }
        return std::to_string(workspace.index);
      }
    }
    return {};
  }

  bool barConfigUsesSlideSurface(const BarConfig& cfg) noexcept { return cfg.isAutoHideEnabled(); }

  bool barSupportsSlideBehavior(const BarConfig& cfg) noexcept { return cfg.isAutoHideEnabled(); }

  bool barPointerHideAllowed(const BarInstance& instance) noexcept {
    if (instance.barConfig.smartAutoHide) {
      return !instance.smartAutoHidePinnedVisible;
    }
    return instance.barConfig.autoHide;
  }

  bool workspaceKeyMatchesAssignment(std::string_view assignmentKey, const Workspace& workspace) {
    if (assignmentKey.empty()) {
      return false;
    }
    if (!workspace.id.empty() && assignmentKey == workspace.id) {
      return true;
    }
    if (!workspace.name.empty() && assignmentKey == workspace.name) {
      return true;
    }
    if (workspace.index > 0 && assignmentKey == std::to_string(workspace.index)) {
      return true;
    }
    return false;
  }

  bool activeWorkspaceHasWindows(const CompositorPlatform& platform, wl_output* output) {
    const auto workspaces = platform.workspaces(output);
    const Workspace* active = nullptr;
    for (const auto& workspace : workspaces) {
      if (workspace.active) {
        active = &workspace;
        break;
      }
    }
    if (active == nullptr) {
      return false;
    }

    const auto assignments = platform.workspaceWindowAssignments(output);
    for (const auto& assignment : assignments) {
      if (assignment.minimizeState.has_value() && assignment.minimizeState->minimized) {
        continue;
      }
      if (workspaceKeyMatchesAssignment(assignment.workspaceKey, *active)) {
        return true;
      }
    }
    if (!assignments.empty()) {
      return false;
    }
    if (platform.hasUnminimizedToplevels(output) == false) {
      return false;
    }
    return active->occupied;
  }

  bool smartAutoHideWantsPinnedVisible(const CompositorPlatform& platform, wl_output* output) {
    if (platform.hasOverviewState() && platform.isOverviewOpen()) {
      return true;
    }
    return !activeWorkspaceHasWindows(platform, output);
  }

  int barAutoHideEdgeGutter(const BarConfig& cfg) noexcept {
    if (!barConfigUsesSlideSurface(cfg) || cfg.marginEdge <= 0) {
      return 0;
    }
    return cfg.marginEdge;
  }

  std::vector<InputRect> barAutoHideSurfaceInputRegion(const BarConfig& cfg, int surfW, int surfH, bool fullSurface) {
    if (surfW <= 0 || surfH <= 0) {
      return {};
    }
    if (fullSurface) {
      return {InputRect{0, 0, surfW, surfH}};
    }

    const int strip = std::min(kAutoHideTriggerPx, cfg.position == "left" || cfg.position == "right" ? surfW : surfH);
    if (cfg.position == "bottom") {
      return {InputRect{0, surfH - strip, surfW, strip}};
    }
    if (cfg.position == "left") {
      return {InputRect{0, 0, strip, surfH}};
    }
    if (cfg.position == "right") {
      return {InputRect{surfW - strip, 0, strip, surfH}};
    }
    return {InputRect{0, 0, surfW, strip}};
  }

  bool pointInsideNode(const Node* node, float sceneX, float sceneY) {
    if (node == nullptr) {
      return false;
    }
    float localX = 0.0F;
    float localY = 0.0F;
    if (!Node::mapFromScene(node, sceneX, sceneY, localX, localY)) {
      return false;
    }
    return localX >= 0.0F && localX < node->width() && localY >= 0.0F && localY < node->height();
  }

  HitTestOutset crossAxisOutsetToSlot(const Node* node, const Node* slot, bool isVertical) {
    if (node == nullptr || slot == nullptr) {
      return {};
    }

    float nodeX = 0.0F;
    float nodeY = 0.0F;
    float slotX = 0.0F;
    float slotY = 0.0F;
    Node::absolutePosition(node, nodeX, nodeY);
    Node::absolutePosition(slot, slotX, slotY);

    if (isVertical) {
      return {
          .left = std::max(0.0F, nodeX - slotX),
          .top = 0.0F,
          .right = std::max(0.0F, (slotX + slot->width()) - (nodeX + node->width())),
          .bottom = 0.0F,
      };
    }

    return {
        .left = 0.0F,
        .top = std::max(0.0F, nodeY - slotY),
        .right = 0.0F,
        .bottom = std::max(0.0F, (slotY + slot->height()) - (nodeY + node->height())),
    };
  }

  void applyBarWidgetHitTargets(Node* node, const Node* slot, bool isVertical) {
    if (node == nullptr || slot == nullptr) {
      return;
    }

    if (dynamic_cast<InputArea*>(node) != nullptr || node->clipChildren()) {
      node->setHitTestOutset(crossAxisOutsetToSlot(node, slot, isVertical));
    }

    for (const auto& child : node->children()) {
      applyBarWidgetHitTargets(child.get(), slot, isVertical);
    }
  }

  Widget* widgetAtPoint(const std::vector<std::unique_ptr<Widget>>& widgets, float sceneX, float sceneY) {
    for (const auto& widgetPtr : std::views::reverse(widgets)) {
      auto* widget = widgetPtr.get();
      if (widget == nullptr
          || widget->isBarClickThrough()
          || widget->outerNode() == nullptr
          || !widget->outerNode()->visible()) {
        continue;
      }
      // Bounds only, never Node::hitTest: hit outsets deliberately extend a widget's clickable
      // band past its ink (bar.cpp applies the hover pill padding that way), and treating that
      // band as "on a widget" would carve unreachable holes out of the dead zone.
      if (pointInsideNode(widget->outerNode(), sceneX, sceneY)) {
        return widget;
      }
    }
    for (const auto& widgetPtr : std::views::reverse(widgets)) {
      auto* widget = widgetPtr.get();
      if (widget == nullptr || widget->isBarClickThrough()) {
        continue;
      }
      auto* root = widget != nullptr ? widget->outerNode() : nullptr;
      auto* bounds = widget != nullptr ? widget->layoutBoundsNode() : nullptr;
      if (root == nullptr || bounds == nullptr || bounds == root || root->parent() != bounds || !bounds->visible()) {
        continue;
      }
      if (pointInsideNode(bounds, sceneX, sceneY)) {
        return widget;
      }
    }
    return nullptr;
  }

  Widget* widgetAtPoint(const BarInstance& instance, float sceneX, float sceneY) {
    if (auto* widget = widgetAtPoint(instance.endWidgets, sceneX, sceneY); widget != nullptr) {
      return widget;
    }
    if (auto* widget = widgetAtPoint(instance.centerWidgets, sceneX, sceneY); widget != nullptr) {
      return widget;
    }
    return widgetAtPoint(instance.startWidgets, sceneX, sceneY);
  }

  std::pair<float, float> surfaceOriginForOutputLocal(const BarInstance& instance, const WaylandOutput& outputInfo) {
    if (instance.surface == nullptr) {
      return {0.0F, 0.0F};
    }
    const auto* surface = instance.surface.get();
    const std::uint32_t anchor = surface->anchor();
    const bool aTop = (anchor & LayerShellAnchor::Top) != 0;
    const bool aBottom = (anchor & LayerShellAnchor::Bottom) != 0;
    const bool aLeft = (anchor & LayerShellAnchor::Left) != 0;
    const bool aRight = (anchor & LayerShellAnchor::Right) != 0;
    const auto mTop = static_cast<float>(surface->marginTop());
    const auto mRight = static_cast<float>(surface->marginRight());
    const auto mBottom = static_cast<float>(surface->marginBottom());
    const auto mLeft = static_cast<float>(surface->marginLeft());
    const auto surfW = static_cast<float>(surface->width());
    const auto surfH = static_cast<float>(surface->height());
    const auto outputW = static_cast<float>(outputInfo.effectiveLogicalWidth());
    const auto outputH = static_cast<float>(outputInfo.effectiveLogicalHeight());

    float x = mLeft;
    float y = mTop;
    if (aRight && !aLeft) {
      x = std::max(0.0F, outputW - mRight - surfW);
    }

    if (aBottom && !aTop) {
      y = std::max(0.0F, outputH - mBottom - surfH);
    }
    return {x, y};
  }

  bool isBarDeadZone(const BarInstance& instance, float sceneX, float sceneY) {
    if (widgetAtPoint(instance, sceneX, sceneY) != nullptr) {
      return false;
    }
    return pointInsideNode(instance.startSection, sceneX, sceneY)
        || pointInsideNode(instance.centerSection, sceneX, sceneY)
        || pointInsideNode(instance.endSection, sceneX, sceneY)
        || pointInsideNode(instance.sceneRoot.get(), sceneX, sceneY);
  }

  // Bar tooltips stay suppressed while any panel opened from the bar is alive.
  void suppressTooltipForOpenPanel(std::string_view panelId) {
    TooltipManager::instance().suppressBarTooltipsForPanel(panelId);
  }

  // The dead zone has no widget to anchor to, so a panel action anchors at the pointer instead.
  void openPanelAtBarPointer(
      BarInstance& instance, float sx, float sy, CompositorPlatform* platform, std::string_view sourceBarName,
      std::string_view panelId, std::string_view context, bool toggle
  ) {
    auto& panelManager = PanelManager::instance();
    if (toggle && panelManager.isOpenPanel(panelId)) {
      panelManager.closePanel();
      return;
    }

    float anchorX = sx;
    float anchorY = sy;
    if (platform != nullptr && instance.output != nullptr) {
      if (const auto* out = platform->findOutputByWl(instance.output); out != nullptr && out->hasUsableGeometry()) {
        const auto [surfaceX, surfaceY] = surfaceOriginForOutputLocal(instance, *out);
        anchorX += surfaceX;
        anchorY += surfaceY;
      }
    }
    panelManager.openPanel(
        std::string(panelId),
        PanelOpenRequest{
            .output = instance.output,
            .anchorX = anchorX,
            .anchorY = anchorY,
            .hasAnchorPosition = true,
            .context = context,
            .sourceBarName = sourceBarName,
        }
    );
  }

  bool dispatchBarDeadZoneGesture(
      BarInstance& instance, noctalia::bar::Gesture gesture, float sx, float sy, CompositorPlatform* platform,
      const noctalia::bar::WidgetActionDispatcher& dispatcher
  ) {
    const auto* action = instance.deadZoneBindings.find(gesture);
    if (action == nullptr) {
      return false;
    }

    if (action->kind == noctalia::bar::WidgetAction::Kind::Ipc && noctalia::bar::isAnchoredPanelVerb(action->verb)) {
      const auto args = noctalia::bar::parsePanelVerbArgs(action->args);
      if (args.panelId.empty()) {
        kLog.error(
            "bar.{}.dead_zone.actions.{}: \"{}\" needs a panel id", instance.barConfig.name, gestureConfigKey(gesture),
            action->verb
        );
        return false;
      }
      openPanelAtBarPointer(
          instance, sx, sy, platform, instance.barConfig.name, args.panelId, args.panelContext,
          action->verb == "panel-toggle"
      );
      return true;
    }

    // The dispatcher reports the command and the failure itself; repeating it here would double
    // every line on a held scroll.
    return dispatcher.run(*action, IpcInvocationContext{.barName = instance.barConfig.name, .output = instance.output});
  }

  bool handleBarDeadZoneButton(
      BarInstance& instance, float sx, float sy, std::uint32_t button, CompositorPlatform* platform,
      const noctalia::bar::WidgetActionDispatcher& dispatcher
  ) {
    if (!isBarDeadZone(instance, sx, sy)) {
      return false;
    }
    const auto gesture = noctalia::bar::gestureForButton(button);
    if (!gesture.has_value()) {
      return false;
    }
    return dispatchBarDeadZoneGesture(instance, *gesture, sx, sy, platform, dispatcher);
  }

  bool handleBarDeadZoneAxis(
      BarInstance& instance, float sx, float sy, const PointerEvent& event, CompositorPlatform* platform,
      const noctalia::bar::WidgetActionDispatcher& dispatcher
  ) {
    if (!isBarDeadZone(instance, sx, sy)) {
      return false;
    }

    // Routed through a scene-less InputArea for detent accumulation. Cycle actions fire once per
    // gesture; other actions fire for every step, matching a widget's `scroll_repeat = "auto"`.
    instance.deadZoneAxisSink.setOnAxisHandler([&](const InputArea::PointerData& data) {
      const auto gesture = noctalia::bar::gestureForScroll(data.axis, data.scrollSteps());
      if (!gesture.has_value()) {
        return false;
      }
      const auto* action = instance.deadZoneBindings.find(*gesture);
      if (!data.scrollStepStartsGesture() && action != nullptr && dispatcher.cycles(*action)) {
        return true;
      }
      return dispatchBarDeadZoneGesture(instance, *gesture, sx, sy, platform, dispatcher);
    });
    return instance.deadZoneAxisSink.dispatchAxis(
        sx, sy, event.axis, event.axisSource, event.axisValue, event.axisDiscrete, event.axisValue120, event.axisLines,
        event.axisGestureSerial
    );
  }

  std::uint32_t positionToAnchor(const std::string& position) {
    if (position == "bottom") {
      return LayerShellAnchor::Bottom | LayerShellAnchor::Left | LayerShellAnchor::Right;
    }
    if (position == "left") {
      return LayerShellAnchor::Top | LayerShellAnchor::Bottom | LayerShellAnchor::Left;
    }
    if (position == "right") {
      return LayerShellAnchor::Top | LayerShellAnchor::Bottom | LayerShellAnchor::Right;
    }
    // Default: top
    return LayerShellAnchor::Top | LayerShellAnchor::Left | LayerShellAnchor::Right;
  }

  // Hover highlight: peak fill alpha of the widget-foreground tint, and the cross-axis inset
  // (logical px, content-scaled) of per-member pills inside capsule groups.
  constexpr float kWidgetHoverFillAlpha = 0.1F;
  constexpr float kGroupHoverCrossInset = 2.0F;

  // Sizes a run's hover overlays after the capsule geometry is final. Single runs (and plain
  // widgets) get one overlay covering the whole shell; group runs get one pill per member so
  // only the hovered member lights up.
  void placeCapsuleHoverBoxes(
      BarCapsuleRun& run, bool isVertical, float shellW, float shellH, float contentX, float contentY,
      float capsuleRadius, float widgetHoverPadding
  ) {
    if (run.hoverBoxes.empty()) {
      return;
    }
    if (run.container == nullptr) {
      Box* box = run.hoverBoxes.front();
      if (box == nullptr) {
        return;
      }
      box->setPosition(0.0F, 0.0F);
      box->setSize(shellW, shellH);
      box->setRadius(capsuleRadius);
      return;
    }
    const float scale = run.contentScale;
    const float crossInset = kGroupHoverCrossInset * scale;
    // Use the normal per-widget inset, independent of the shared capsule's configurable
    // padding, so grouped and standalone widgets receive the same hover treatment.
    const float mainInset = widgetHoverPadding * scale;
    const float shellMain = isVertical ? shellH : shellW;
    const float shellCross = isVertical ? shellW : shellH;
    const float contentMain = isVertical ? contentY : contentX;
    const float crossExtent = std::max(0.0F, shellCross - 2.0F * crossInset);
    for (std::size_t i = 0; i < run.widgets.size() && i < run.hoverBoxes.size(); ++i) {
      // outerNode(), not root(): the outer gesture area is what the run container lays out, so it
      // carries the member's position; root() sits at (0,0) inside it.
      Node* member = run.widgets[i] != nullptr ? run.widgets[i]->outerNode() : nullptr;
      Box* box = run.hoverBoxes[i];
      if (member == nullptr || box == nullptr) {
        continue;
      }
      // Skip hidden members — Flex leaves them at stale (0,0) geometry.
      if (!member->visible() || !member->participatesInLayout()) {
        box->setSize(0.0F, 0.0F);
        continue;
      }
      const float rootStart = contentMain + (isVertical ? member->y() : member->x());
      const float rootExtent = isVertical ? member->height() : member->width();
      const float mainStart = std::max(0.0F, rootStart - mainInset);
      const float mainExtent = std::max(0.0F, std::min(shellMain, rootStart + rootExtent + mainInset) - mainStart);
      if (isVertical) {
        box->setPosition(crossInset, mainStart);
        box->setSize(crossExtent, mainExtent);
      } else {
        box->setPosition(mainStart, crossInset);
        box->setSize(mainExtent, crossExtent);
      }
      const float pillRadius = std::max(0.0F, std::min(box->width(), box->height()) * 0.5F);
      box->setRadius(std::min(pillRadius, std::max(0.0F, capsuleRadius - crossInset)));
    }
  }

  struct CapsuleMemberGeometry {
    std::size_t widgetIndex = 0;
    float x = 0.0F;
    float y = 0.0F;
    float width = 0.0F;
    float height = 0.0F;
    float sliceStart = 0.0F;
    float sliceEnd = 0.0F;

    float mainStart(bool isVertical) const noexcept { return isVertical ? y : x; }
    float mainEnd(bool isVertical) const noexcept { return mainStart(isVertical) + (isVertical ? height : width); }
  };

  std::vector<CapsuleMemberGeometry>
  capsuleMemberSlices(const BarCapsuleRun& run, bool isVertical, float widgetHoverPadding) {
    std::vector<CapsuleMemberGeometry> members;
    if (run.shell == nullptr) {
      return members;
    }
    members.reserve(run.widgets.size());

    float shellX = 0.0F;
    float shellY = 0.0F;
    Node::absolutePosition(run.shell, shellX, shellY);
    for (std::size_t i = 0; i < run.widgets.size(); ++i) {
      Widget* widget = run.widgets[i];
      Node* root = widget != nullptr ? widget->outerNode() : nullptr;
      if (root == nullptr || !root->visible() || !root->participatesInLayout() || !root->hitTestVisible()) {
        continue;
      }

      float rootX = 0.0F;
      float rootY = 0.0F;
      Node::absolutePosition(root, rootX, rootY);
      members.push_back(
          CapsuleMemberGeometry{
              .widgetIndex = i,
              .x = rootX - shellX,
              .y = rootY - shellY,
              .width = root->width(),
              .height = root->height(),
          }
      );
    }

    const float shellMain = isVertical ? run.shell->height() : run.shell->width();
    for (std::size_t i = 0; i < members.size(); ++i) {
      auto& member = members[i];
      const float memberStart = member.mainStart(isVertical);
      const float memberEnd = member.mainEnd(isVertical);
      const float pad = widgetHoverPadding * run.widgets[member.widgetIndex]->contentScale();
      float before = pad;
      float after = pad;

      if (i > 0) {
        before = std::min(before, std::max(0.0F, (memberStart - members[i - 1].mainEnd(isVertical)) * 0.5F));
      }
      if (i + 1 < members.size()) {
        after = std::min(after, std::max(0.0F, (members[i + 1].mainStart(isVertical) - memberEnd) * 0.5F));
      }

      if (members.size() > 1) {
        if (i == 0) {
          before = after;
        }
        if (i + 1 == members.size()) {
          after = before;
        }
      }
      if (run.hasPaintedCapsuleBackground) {
        if (i == 0) {
          before = std::min(before, std::max(0.0F, memberStart));
        }
        if (i + 1 == members.size()) {
          after = std::min(after, std::max(0.0F, shellMain - memberEnd));
        }
      }
      member.sliceStart = memberStart - before;
      member.sliceEnd = memberEnd + after;
    }
    return members;
  }

  // Extends each member's hit target across the capsule padding and half the gap to its
  // neighbors, so hover/click coverage matches the capsule ink instead of stopping at the
  // content edge. Runs after applyBarWidgetHitTargets (which replaces outsets each layout).
  void extendCapsuleHitTargets(std::vector<BarCapsuleRun>& runs, bool isVertical, float widgetHoverPadding) {
    for (auto& run : runs) {
      if (run.shell == nullptr || run.hoverBoxes.empty()) {
        continue;
      }

      // Single runs (capsule or ghost pill): the hover overlay rect is the hit region.
      if (run.container == nullptr) {
        Widget* widget = !run.widgets.empty() ? run.widgets.front() : nullptr;
        Box* box = run.hoverBoxes.front();
        auto* area = widget != nullptr ? widget->outerNode() : nullptr;
        if (area == nullptr || box == nullptr || !area->visible() || !area->participatesInLayout()) {
          continue;
        }
        const float areaStart = isVertical ? area->y() : area->x();
        const float areaEnd = areaStart + (isVertical ? area->height() : area->width());
        const float boxStart = isVertical ? box->y() : box->x();
        const float boxEnd = boxStart + (isVertical ? box->height() : box->width());
        auto outset = area->hitTestOutset();
        if (isVertical) {
          outset.top += std::max(0.0F, areaStart - boxStart);
          outset.bottom += std::max(0.0F, boxEnd - areaEnd);
        } else {
          outset.left += std::max(0.0F, areaStart - boxStart);
          outset.right += std::max(0.0F, boxEnd - areaEnd);
        }
        area->setHitTestOutset(outset);
        continue;
      }

      // Tile only laid-out members; hidden ones keep stale geometry, and members clipped out of a
      // collapsed accordion are input-suppressed so their slice belongs to the visible member.
      const auto laidOut = capsuleMemberSlices(run, isVertical, widgetHoverPadding);
      const float shellMain = isVertical ? run.shell->height() : run.shell->width();
      float minSliceStart = 0.0F;
      float maxSliceEnd = shellMain;
      for (const auto& member : laidOut) {
        const std::size_t i = member.widgetIndex;
        Node* area = run.widgets[i]->outerNode();
        const float memberStart = member.mainStart(isVertical);
        const float memberEnd = member.mainEnd(isVertical);
        const float sliceStart = member.sliceStart;
        const float sliceEnd = member.sliceEnd;
        minSliceStart = std::min(minSliceStart, sliceStart);
        maxSliceEnd = std::max(maxSliceEnd, sliceEnd);

        auto outset = area->hitTestOutset();
        const float before = std::max(0.0F, memberStart - sliceStart);
        const float after = std::max(0.0F, sliceEnd - memberEnd);
        if (isVertical) {
          outset.top += before;
          outset.bottom += after;
        } else {
          outset.left += before;
          outset.right += after;
        }
        area->setHitTestOutset(outset);
      }
      auto shellOutset = run.shell->hitTestOutset();
      if (isVertical) {
        shellOutset.top += std::max(0.0F, -minSliceStart);
        shellOutset.bottom += std::max(0.0F, maxSliceEnd - shellMain);
      } else {
        shellOutset.left += std::max(0.0F, -minSliceStart);
        shellOutset.right += std::max(0.0F, maxSliceEnd - shellMain);
      }
      run.shell->setHitTestOutset(shellOutset);
    }
  }

  struct BarVisualGeometry {
    float x = 0.0F;
    float y = 0.0F;
    float width = 0.0F;
    float height = 0.0F;
  };

  struct BarSurfaceSpec {
    std::int32_t marginTop = 0;
    std::int32_t marginRight = 0;
    std::int32_t marginBottom = 0;
    std::int32_t marginLeft = 0;
    std::uint32_t surfaceWidth = 0;
    std::uint32_t surfaceHeight = 0;
    std::int32_t exclusiveZone = 0;
  };

  BarSurfaceSpec computeBarSurfaceSpec(const BarConfig& barConfig, const ShadowStyle& shadowConfig) {
    const bool vertical = (barConfig.position == "left" || barConfig.position == "right");
    const bool isBottom = barConfig.position == "bottom";
    const bool isRight = barConfig.position == "right";
    const std::int32_t mEnds = barConfig.marginEnds.px();
    const std::int32_t mEdge = barConfig.marginEdge;
    const auto sb = surface_shadow::bleed(barConfig.shadow, shadowConfig);
    const int edgeGutter = barAutoHideEdgeGutter(barConfig);
    const auto concave = barConcaveShape(barConfig);
    const int insetL = static_cast<int>(std::ceil(std::max(0.0F, concave.logicalInset.left)));
    const int insetT = static_cast<int>(std::ceil(std::max(0.0F, concave.logicalInset.top)));
    const int insetR = static_cast<int>(std::ceil(std::max(0.0F, concave.logicalInset.right)));
    const int insetB = static_cast<int>(std::ceil(std::max(0.0F, concave.logicalInset.bottom)));
    // Reserve room for a concave-corner spike on the inner edge (opaque bar material),
    // in addition to the shadow bleed that renders beyond the spike tips.
    const int concaveBulge = static_cast<int>(std::lround(concave.innerBulge));

    const std::int32_t edgeMargin = barEdgeLayerMargin(barConfig, shadowConfig);

    BarSurfaceSpec spec;
    if (!vertical) {
      spec.marginLeft = std::max(0, mEnds - sb.left - insetL);
      spec.marginRight = std::max(0, mEnds - sb.right - insetR);
      if (isBottom) {
        if (edgeGutter > 0) {
          // Surface reaches the screen edge (no layer margin); the margin is folded
          // into the surface as a gutter on the edge side. Do not add the edge-side
          // bleed here — it lives inside the gutter, not beyond it.
          spec.surfaceHeight = static_cast<std::uint32_t>(sb.up + concaveBulge + barConfig.thickness + edgeGutter);
        } else {
          spec.marginBottom = edgeMargin;
          spec.surfaceHeight =
              static_cast<std::uint32_t>(sb.up + concaveBulge + barConfig.thickness + std::min(mEdge, sb.down));
        }
      } else {
        if (edgeGutter > 0) {
          spec.surfaceHeight = static_cast<std::uint32_t>(sb.down + concaveBulge + barConfig.thickness + edgeGutter);
        } else {
          spec.marginTop = edgeMargin;
          spec.surfaceHeight =
              static_cast<std::uint32_t>(std::min(mEdge, sb.up) + barConfig.thickness + sb.down + concaveBulge);
        }
      }
    } else {
      spec.marginTop = std::max(0, mEnds - sb.up - insetT);
      spec.marginBottom = std::max(0, mEnds - sb.down - insetB);
      if (isRight) {
        if (edgeGutter > 0) {
          spec.surfaceWidth = static_cast<std::uint32_t>(sb.left + concaveBulge + barConfig.thickness + edgeGutter);
        } else {
          spec.marginRight = edgeMargin;
          spec.surfaceWidth =
              static_cast<std::uint32_t>(sb.left + concaveBulge + barConfig.thickness + std::min(mEdge, sb.right));
        }
      } else {
        if (edgeGutter > 0) {
          spec.surfaceWidth = static_cast<std::uint32_t>(sb.right + concaveBulge + barConfig.thickness + edgeGutter);
        } else {
          spec.marginLeft = edgeMargin;
          spec.surfaceWidth =
              static_cast<std::uint32_t>(std::min(mEdge, sb.left) + barConfig.thickness + sb.right + concaveBulge);
        }
      }
    }

    spec.exclusiveZone = barConfig.reserveSpace ? reservedBarExclusiveZone(barConfig, shadowConfig) : 0;
    return spec;
  }

  float
  barInnerSurfaceExtension(const BarConfig& cfg, const ShadowStyle& shadow, float surfaceWidth, float surfaceHeight) {
    const auto base = computeBarSurfaceSpec(cfg, shadow);
    const bool isVertical = (cfg.position == "left" || cfg.position == "right");
    const float current = isVertical ? surfaceWidth : surfaceHeight;
    const auto normal = static_cast<float>(isVertical ? base.surfaceWidth : base.surfaceHeight);
    return std::max(0.0F, current - normal);
  }

  // Returns true when two bar configs would produce an identical layer-shell
  // surface (same anchor, size, exclusive zone, namespace). When true, an
  // existing BarInstance can be retained on reload and only its widget tree
  // rebuilt — avoiding the screen-shift caused by destroying and recreating
  // the exclusive zone.
  bool barConfigSurfaceFieldsEqual(
      const BarConfig& a, const BarConfig& b, const ShadowStyle& previousShadow, const ShadowStyle& nextShadow
  ) {
    const bool sameShadowSurface =
        (!a.shadow && !b.shadow) || surface_shadow::sameSurfaceMetrics(previousShadow, nextShadow);
    return a.name == b.name
        && a.position == b.position
        && a.enabled == b.enabled
        && a.autoHide == b.autoHide
        && a.smartAutoHide == b.smartAutoHide
        && a.reserveSpace == b.reserveSpace
        && a.layer == b.layer
        && a.thickness == b.thickness
        // Corner radii feed the concave-corner bulge, which changes the surface size.
        && a.radiusTopLeft == b.radiusTopLeft
        && a.radiusTopRight == b.radiusTopRight
        && a.radiusBottomLeft == b.radiusBottomLeft
        && a.radiusBottomRight == b.radiusBottomRight
        && a.concaveEdgeCorners == b.concaveEdgeCorners
        && a.marginEnds == b.marginEnds
        && a.marginEdge == b.marginEdge
        && a.shadow == b.shadow
        && sameShadowSurface
        && a.monitorOverrides == b.monitorOverrides;
  }

  bool barSurfaceOrderRequiresRecreate(const std::vector<BarConfig>& previous, const std::vector<BarConfig>& next) {
    std::vector<std::string> preserved;
    preserved.reserve(previous.size());
    for (const auto& oldBar : previous) {
      const auto it = std::ranges::find(next, oldBar.name, &BarConfig::name);
      if (it != next.end()) {
        preserved.push_back(oldBar.name);
      }
    }

    if (preserved.size() > next.size()) {
      return true;
    }
    for (std::size_t i = 0; i < preserved.size(); ++i) {
      if (next[i].name != preserved[i]) {
        return true;
      }
    }
    return false;
  }

  BarVisualGeometry computeBarVisualGeometry(
      const BarConfig& cfg, const ShadowStyle& shadow, float surfaceWidth, float surfaceHeight,
      float innerSurfaceExtension = 0.0F
  ) {
    const auto barThickness = static_cast<float>(cfg.thickness);
    const auto marginEnds = static_cast<float>(cfg.marginEnds.px());
    const auto marginEdge = static_cast<float>(cfg.marginEdge);
    const bool isBottom = cfg.position == "bottom";
    const bool isRight = cfg.position == "right";
    const bool isVertical = (cfg.position == "left" || cfg.position == "right");
    const auto sbi = surface_shadow::bleed(cfg.shadow, shadow);
    const auto concave = barConcaveShape(cfg);
    const float insetL = std::ceil(std::max(0.0F, concave.logicalInset.left));
    const float insetT = std::ceil(std::max(0.0F, concave.logicalInset.top));
    const float insetR = std::ceil(std::max(0.0F, concave.logicalInset.right));
    const float insetB = std::ceil(std::max(0.0F, concave.logicalInset.bottom));
    const auto bleedLeft = static_cast<float>(sbi.left);
    const auto bleedRight = static_cast<float>(sbi.right);
    const auto bleedUp = static_cast<float>(sbi.up);
    const auto bleedDown = static_cast<float>(sbi.down);
    // For bottom/right bars the inner edge is the origin side, so the concave spike
    // pushes the body inward by its bulge. Top/left bars grow away from the origin
    // and need no body shift. Gutter (auto-hide) placements derive from the surface
    // size, which already includes the bulge, so they shift automatically.
    const float concaveBulge = concave.innerBulge;

    if (isVertical) {
      // Vertical bar: edge gap is left/right, ends inset is top/bottom.
      const float y = std::min(marginEnds, bleedUp) + insetT;
      float x = isRight ? (bleedLeft + concaveBulge) : std::min(marginEdge, bleedLeft);
      if (const int gutter = barAutoHideEdgeGutter(cfg); gutter > 0) {
        // The gutter equals marginEdge and sits between the screen edge and the bar.
        // Position the bar exactly marginEdge from the edge so it matches the
        // non-auto-hide placement; the edge-side shadow bleeds into the gutter.
        if (isRight) {
          x = surfaceWidth - static_cast<float>(gutter) - barThickness;
        } else {
          x = static_cast<float>(gutter);
        }
      } else if (isRight) {
        x += innerSurfaceExtension;
      }
      return {
          .x = x,
          .y = y,
          .width = barThickness,
          .height = surfaceHeight - y - std::min(marginEnds, bleedDown) - insetB,
      };
    }

    // Horizontal bar: edge gap is top/bottom, ends inset is left/right.
    const float x = std::min(marginEnds, bleedLeft) + insetL;
    float y = isBottom ? (bleedUp + concaveBulge) : std::min(marginEdge, bleedUp);
    if (const int gutter = barAutoHideEdgeGutter(cfg); gutter > 0) {
      if (isBottom) {
        y = surfaceHeight - static_cast<float>(gutter) - barThickness;
      } else {
        y = static_cast<float>(gutter);
      }
    } else if (isBottom) {
      y += innerSurfaceExtension;
    }
    return {
        .x = x,
        .y = y,
        .width = surfaceWidth - x - std::min(marginEnds, bleedRight) - insetR,
        .height = barThickness,
    };
  }

  InputRect barContentInputRegion(const BarConfig& cfg, const ShadowStyle& shadow, int surfW, int surfH) {
    const float innerSurfaceExtension =
        barInnerSurfaceExtension(cfg, shadow, static_cast<float>(surfW), static_cast<float>(surfH));
    const auto barVisual = computeBarVisualGeometry(
        cfg, shadow, static_cast<float>(surfW), static_cast<float>(surfH), innerSurfaceExtension
    );
    return InputRect{
        static_cast<int>(barVisual.x), static_cast<int>(barVisual.y), static_cast<int>(barVisual.width),
        static_cast<int>(barVisual.height)
    };
  }

  // Click-through dead zone: one rect per interactive widget, spanning the bar's thickness and padded
  // along the bar by the capsule padding that widens widget hit targets past their bounds. Spacers and
  // passive widgets are dead zone (see widgetAtPoint), so they pass through too.
  std::vector<InputRect> barWidgetsInputRegion(const BarInstance& instance, const InputRect& bar) {
    const bool isVertical = (instance.barConfig.position == "left" || instance.barConfig.position == "right");
    const float pad = instance.barConfig.widgetCapsulePadding;
    std::vector<InputRect> rects;
    for (const auto* widgets : {&instance.startWidgets, &instance.centerWidgets, &instance.endWidgets}) {
      for (const auto& widget : *widgets) {
        const Node* node = widget != nullptr ? widget->outerNode() : nullptr;
        if (node == nullptr
            || widget->isBarClickThrough()
            || !node->visible()
            || node->width() <= 0.0F
            || node->height() <= 0.0F) {
          continue;
        }
        float x = 0.0F;
        float y = 0.0F;
        Node::absolutePosition(node, x, y);
        if (isVertical) {
          const int top = std::max(bar.y, static_cast<int>(std::floor(y - pad)));
          const int bottom = std::min(bar.y + bar.height, static_cast<int>(std::ceil(y + node->height() + pad)));
          if (bottom > top) {
            rects.push_back(InputRect{bar.x, top, bar.width, bottom - top});
          }
        } else {
          const int left = std::max(bar.x, static_cast<int>(std::floor(x - pad)));
          const int right = std::min(bar.x + bar.width, static_cast<int>(std::ceil(x + node->width() + pad)));
          if (right > left) {
            rects.push_back(InputRect{left, bar.y, right - left, bar.height});
          }
        }
      }
    }
    return rects;
  }

  std::pair<float, float> computeAutoHideHiddenDelta(
      bool isVertical, bool isBottom, bool isRight, float w, float h, float contentLeft, float contentTop,
      float contentRight, float contentBottom
  ) {
    const float k = kAutoHideSlideExtraPx;
    if (!isVertical) {
      if (isBottom) {
        return {0.0F, (h - contentTop) + k};
      }
      return {0.0F, -(contentBottom + k)};
    }
    if (isRight) {
      return {(w - contentLeft) + k, 0.0F};
    }
    return {-(contentRight + k), 0.0F};
  }

  void
  applyBarShadowStyle(BarInstance& instance, const ShadowStyle& shadowConfig, float surfaceWidth, float surfaceHeight) {
    if (instance.shadow == nullptr) {
      return;
    }

    const auto concave = barConcaveShape(instance.barConfig);
    const float innerSurfaceExtension =
        barInnerSurfaceExtension(instance.barConfig, shadowConfig, surfaceWidth, surfaceHeight);
    const auto barVisual =
        computeBarVisualGeometry(instance.barConfig, shadowConfig, surfaceWidth, surfaceHeight, innerSurfaceExtension);
    // Shadow follows the same shape as the background: the body expanded outward by
    // the concave inset into the visual rect, so concave spikes cast a matching shadow.
    const float barAreaW = barVisual.width + concave.logicalInset.left + concave.logicalInset.right;
    const float barAreaH = barVisual.height + concave.logicalInset.top + concave.logicalInset.bottom;
    const float bgOpacity = std::clamp(instance.barConfig.backgroundOpacity, 0.0F, 1.0F);
    const auto shadowOff = shadowDirectionOffset(shadowConfig.direction);
    const float shadowX = barVisual.x - concave.logicalInset.left + static_cast<float>(shadowOff.x);
    const float shadowY = barVisual.y - concave.logicalInset.top + static_cast<float>(shadowOff.y);
    RoundedRectStyle shadowStyle = surface_shadow::style(
        shadowConfig, bgOpacity,
        surface_shadow::Shape{.corners = concave.corners, .logicalInset = concave.logicalInset, .radius = concave.radii}
    );

    const bool panelShadowExclusion = instance.attachedPanelGeometry.has_value()
        && instance.attachedPanelGeometry->width > 0.0F
        && instance.attachedPanelGeometry->height > 0.0F;
    if (panelShadowExclusion) {
      const auto& attached = *instance.attachedPanelGeometry;
      const float convexRadius = std::max(0.0F, attached.cornerRadius);
      const float bulgeRadius = std::max(0.0F, attached.bulgeRadius);
      const std::string_view barPosition = instance.barConfig.position;
      const auto corners = attached_panel::cornerShapes(barPosition);
      const auto pickRadius = [&](CornerShape shape) {
        return shape == CornerShape::Concave ? bulgeRadius : convexRadius;
      };
      shadowStyle.shadowExclusion = true;
      shadowStyle.shadowExclusionOffsetX = shadowX - attached.x;
      shadowStyle.shadowExclusionOffsetY = shadowY - attached.y;
      shadowStyle.shadowExclusionWidth = attached.width;
      shadowStyle.shadowExclusionHeight = attached.height;
      shadowStyle.shadowExclusionCorners = corners;
      shadowStyle.shadowExclusionLogicalInset = attached_panel::logicalInset(barPosition, bulgeRadius);
      shadowStyle.shadowExclusionRadius =
          Radii{pickRadius(corners.tl), pickRadius(corners.tr), pickRadius(corners.br), pickRadius(corners.bl)};
    }

    auto configureShadow = [&](Box* node, float x, float y) {
      if (node == nullptr) {
        return;
      }
      node->setStyle(shadowStyle);
      node->setZIndex(-1);
      node->setPosition(x, y);
      node->setSize(barAreaW, barAreaH);
    };

    instance.shadow->setHitTestVisible(false);
    instance.shadow->setVisible(true);
    configureShadow(instance.shadow, shadowX, shadowY);

    if (instance.shadowLeftClip != nullptr) {
      instance.shadowLeftClip->setVisible(false);
    }
    if (instance.shadowRightClip != nullptr) {
      instance.shadowRightClip->setVisible(false);
    }
  }

  void layoutBarSections(
      BarInstance& instance, Renderer& renderer, float barAreaW, float barAreaH, float padding, bool isVertical
  ) {
    const float slotCross = isVertical ? barAreaW : barAreaH;

    // Capsule cross-size is a fraction of the bar thickness (capsule_thickness), the same for every capsule
    // regardless of per-widget content scale. The max() guard keeps a thin bar from yielding a 0px capsule.
    const float capsuleCross = std::max(1.0F, std::round(slotCross * instance.barConfig.capsuleThickness));

    auto layoutWidgets = [&](std::vector<std::unique_ptr<Widget>>& widgets) {
      for (auto& widget : widgets) {
        if (auto* tray = dynamic_cast<TrayWidget*>(widget.get())) {
          tray->setCapsuleCross(capsuleCross);
        }
        if (widget->root() != nullptr) {
          widget->layout(renderer, barAreaW, barAreaH);
        }
      }
    };
    layoutWidgets(instance.startWidgets);
    layoutWidgets(instance.centerWidgets);
    layoutWidgets(instance.endWidgets);

    auto finalizeCapsules = [isVertical, capsuleCross, widgetHoverPadding = instance.barConfig.widgetCapsulePadding,
                             &renderer](std::vector<BarCapsuleRun>& runs) {
      for (auto& run : runs) {
        Node* shell = run.shell;
        Box* bg = run.bg;
        Node* content = run.content;
        if (shell == nullptr || bg == nullptr || content == nullptr) {
          continue;
        }
        if (run.container != nullptr) {
          run.container->layout(renderer);
        }

        bool hasVisibleContent = false;
        bool hasCapsuleContent = false;
        for (Widget* widget : run.widgets) {
          if (widget == nullptr || widget->root() == nullptr) {
            continue;
          }
          hasVisibleContent = hasVisibleContent || widget->root()->visible();
          hasCapsuleContent = hasCapsuleContent || widget->shouldShowBarCapsule();
        }
        const bool hasPaintedFill = resolveColorSpec(scaleAlpha(run.spec.fill, run.spec.opacity)).a > 0.0F;
        const bool hasPaintedBorder =
            run.spec.border.has_value() && run.spec.borderWidth > 0.0F && resolveColorSpec(*run.spec.border).a > 0.0F;
        run.hasPaintedCapsuleBackground = hasCapsuleContent && (hasPaintedFill || hasPaintedBorder);

        shell->setVisible(hasVisibleContent);
        const float scale = run.contentScale;
        const float iw = content->width();
        const float ih = content->height();
        auto memberMainPos = [isVertical](const Node* node) { return isVertical ? node->y() : node->x(); };
        auto memberMainExtent = [isVertical](const Node* node) { return isVertical ? node->height() : node->width(); };
        auto clearAccordionSuppression = [&run] {
          for (Widget* widget : run.widgets) {
            if (widget != nullptr) {
              widget->setBarPointerSuppressed(false);
            }
          }
        };
        if (!hasCapsuleContent) {
          shell->setSize(iw, ih);
          if (run.accordionClip != nullptr) {
            run.accordionClip->setPosition(0.0F, 0.0F);
            run.accordionClip->setSize(iw, ih);
          }
          content->setPosition(0.0F, 0.0F);
          bg->setVisible(false);
          bg->setPosition(0.0F, 0.0F);
          bg->setSize(iw, ih);
          placeCapsuleHoverBoxes(run, isVertical, iw, ih, 0.0F, 0.0F, std::min(iw, ih) * 0.5F, widgetHoverPadding);
          // No pill to hover: the group renders full-size, so nothing may stay input-suppressed.
          if (run.accordion) {
            clearAccordionSuppression();
          }
          continue;
        }
        const float pad = run.spec.padding * scale;
        const float padMain = pad;
        const float fullMain = isVertical ? ih : iw;
        // Collapsed accordion: the shell only spans its always-visible member; the rest are clipped
        // out and revealed as the hover progress lerps the main extent up to the full content size.
        const bool accordionStartDir = run.accordion && run.accordionDirection == BarAccordionDirection::Start;
        float revealMain = fullMain;
        if (run.accordion) {
          const Node* visibleMember = nullptr;
          auto laidOut = [](const Widget* widget) {
            const Node* node = widget != nullptr ? widget->outerNode() : nullptr;
            return node != nullptr && node->visible() && node->participatesInLayout() ? node : nullptr;
          };
          if (run.accordionVisibleIndex < run.widgets.size()) {
            visibleMember = laidOut(run.widgets[run.accordionVisibleIndex]);
          }
          if (visibleMember == nullptr) {
            // The configured first member is hidden: anchor on the laid-out member at the pill's fixed edge.
            for (Widget* widget : run.widgets) {
              if (const Node* node = laidOut(widget); node != nullptr) {
                visibleMember = node;
                if (!accordionStartDir) {
                  break;
                }
              }


            }
          }
          if (visibleMember != nullptr) {
            const float visMain = memberMainExtent(visibleMember);
            const float progress = std::clamp(run.accordionProgress, 0.0F, 1.0F);
            revealMain = visMain + (fullMain - visMain) * progress;
          }
          // Match Flex's logical-pixel positions so right-anchored siblings keep a stable rounding phase.
          revealMain = std::ceil(revealMain);
        }
        // Cross-size is the fixed capsuleCross, independent of per-widget content scale: scaling a widget
        // enlarges its glyph/text inside the fixed-height pill rather than resizing the capsule (so a
        // differently scaled member can't grow or split its capsule group). The main axis is content plus
        // per-widget padding, so an icon-only widget reads as a near-circular pill at the default padding
        // and widens as padding increases.
        const float shellMain = revealMain + 2.0F * padMain;
        const float shellCross = capsuleCross;
        const float shellW = isVertical ? shellCross : shellMain;
        const float shellH = isVertical ? shellMain : shellCross;
        // Start-direction accordions pin the content's end edge, so the always-visible last member
        // stays put while the hidden ones unfold off the pill's leading edge.
        const float contentMain = accordionStartDir ? shellMain - padMain - fullMain : padMain;
        const float contentX = isVertical ? (shellW - iw) * 0.5F : contentMain;
        const float contentY = isVertical ? contentMain : (shellH - ih) * 0.5F;
        shell->setSize(shellW, shellH);
        bg->setVisible(true);
        bg->setPosition(0.0F, 0.0F);
        bg->setSize(shellW, shellH);
        if (run.accordionClip != nullptr) {
          // Reveal window: [padMain, padMain + revealMain] in shell coordinates, for both directions.
          if (isVertical) {
            run.accordionClip->setPosition(0.0F, padMain);
            run.accordionClip->setSize(shellCross, revealMain);
          } else {
            run.accordionClip->setPosition(padMain, 0.0F);
            run.accordionClip->setSize(revealMain, shellCross);
          }
          content->setPosition(contentX - (isVertical ? 0.0F : padMain), contentY - (isVertical ? padMain : 0.0F));
        } else {
          content->setPosition(contentX, contentY);
        }
        const Widget* radiusSource = !run.widgets.empty() ? run.widgets.front() : nullptr;
        const float capsuleRadius = radiusSource != nullptr ? radiusSource->resolvedBarCapsuleRadius(shellW, shellH)
                                                            : std::max(0.0F, std::min(shellW, shellH) * 0.5F);
        bg->setRadius(capsuleRadius);
        if (run.container == nullptr) {
          placeCapsuleHoverBoxes(
              run, isVertical, shellW, shellH, contentX, contentY, capsuleRadius, widgetHoverPadding
          );
        }
        // Members outside the reveal window are clipped out; while collapsed (or collapsing) the
        // non-primary members are pointer-suppressed by reveal window so their hidden slots don't
        // capture clicks. While expanded, every valid layout member stays unsuppressed so hover
        // tracking and member interactions remain active across the reveal animation.
        if (run.accordion) {
          for (Widget* widget : run.widgets) {
            const Node* node = widget != nullptr ? widget->outerNode() : nullptr;
            if (widget == nullptr || node == nullptr || !node->visible() || !node->participatesInLayout()) {
              if (widget != nullptr) {
                widget->setBarPointerSuppressed(false);
              }
              continue;
            }
            if (run.accordionExpanded) {
              widget->setBarPointerSuppressed(false);
            } else {
              const float memberStart = contentMain + memberMainPos(node);
              const float memberEnd = memberStart + memberMainExtent(node);
              const bool memberFullyVisible = memberStart >= padMain - 0.5F && memberEnd <= padMain + revealMain + 0.5F;
              widget->setBarPointerSuppressed(!memberFullyVisible);
            }
          }
        }
      }
    };
    finalizeCapsules(instance.startCapsuleRuns);
    finalizeCapsules(instance.centerCapsuleRuns);
    finalizeCapsules(instance.endCapsuleRuns);

    // When bar touches screen edge, put the padding inside the sections, and extend the hit targets of
    // the first/last widgets to cover the area. So clicking on the screen edge still triggers the widget.
    const bool screenEdgeClick = instance.barConfig.marginEnds.px() == 0 && padding > 0;
    const float paddingInsideSection = screenEdgeClick ? padding : 0.0F;
    const float contentMainStart = screenEdgeClick ? 0.0F : padding;
    const float contentMainEnd =
        std::max(contentMainStart, (isVertical ? barAreaH : barAreaW) - (screenEdgeClick ? 0.0F : padding));
    const float contentMainSpan = std::max(0.0F, contentMainEnd - contentMainStart);

    auto configureSlot = [&](Node* slot, float mainOffset, float mainSize) {
      slot->setClipChildren(true);
      if (isVertical) {
        slot->setPosition(0.0F, mainOffset);
        slot->setSize(slotCross, mainSize);
      } else {
        slot->setPosition(mainOffset, 0.0F);
        slot->setSize(mainSize, slotCross);
      }
    };

    auto configureSection = [&](Flex* section, FlexJustify justify) {
      section->setJustify(justify);
      section->layout(renderer);
    };

    auto laneExpands = [](const Flex* section) {
      return std::ranges::any_of(section->children(), [](const auto& child) { return child->flexGrow() > 0.0F; });
    };

    // Flex only hands out free space once the lane's main size is known, so an expanding lane is laid out again
    // at its slot size. Not when its content overflows the slot: the natural size keeps the overflow clipping
    // from the far end, which is what keeps the end lane's last widgets reachable.
    auto stretchLaneToSlot = [&](Flex* section, float slotMain) {
      const float naturalMain = isVertical ? section->height() : section->width();
      if (!laneExpands(section) || slotMain <= naturalMain) {
        return;
      }
      section->arrange(
          renderer,
          isVertical ? LayoutRect{.width = section->width(), .height = slotMain}
                     : LayoutRect{.width = slotMain, .height = section->height()}
      );
    };

    if (screenEdgeClick) {
      if (isVertical) {
        instance.startSection->setPadding(paddingInsideSection, 0.0F, 0.0F, 0.0F);
        instance.endSection->setPadding(0.0F, 0.0F, paddingInsideSection, 0.0F);
      } else {
        instance.startSection->setPadding(0.0F, 0.0F, 0.0F, paddingInsideSection);
        instance.endSection->setPadding(0.0F, paddingInsideSection, 0.0F, 0.0F);
      }
    } else {
      instance.startSection->setPadding(0.0F);
      instance.endSection->setPadding(0.0F);
    }

    configureSection(instance.startSection, FlexJustify::Start);
    configureSection(instance.centerSection, FlexJustify::Center);
    configureSection(instance.endSection, FlexJustify::End);

    // Anchor mode: if a center widget is flagged as the anchor, pin its center to the
    // bar midline so surrounding siblings growing/shrinking cannot drift it sideways.
    const Node* anchorNode = nullptr;
    for (const auto& widget : instance.centerWidgets) {
      if (widget != nullptr && widget->isAnchor() && widget->layoutBoundsNode() != nullptr) {
        anchorNode = widget->layoutBoundsNode();
        break;
      }
    }

    const float barMidline = contentMainStart + contentMainSpan * 0.5F;
    const float centerNaturalMain = isVertical ? instance.centerSection->height() : instance.centerSection->width();

    // Sections sit on whole pixels; a fractional origin blurs every widget in the section.
    float centerSlotStart;
    float centerSlotMain;
    float centerSectionOffset; // offset of section origin within its slot along main axis
    if (anchorNode != nullptr) {
      const float anchorOffsetInSection = isVertical ? anchorNode->y() : anchorNode->x();
      const float anchorSpan = isVertical ? anchorNode->height() : anchorNode->width();
      const float anchorCenterInSection = anchorOffsetInSection + anchorSpan * 0.5F;
      // Place the section so that the anchor's center sits at barMidline.
      float desiredSectionStart = barMidline - anchorCenterInSection;
      // Clamp so the section stays within the content area.
      const float maxStart = contentMainEnd - centerNaturalMain;
      desiredSectionStart = std::clamp(
          std::round(desiredSectionStart), contentMainStart, std::max(contentMainStart, std::floor(maxStart))
      );
      centerSlotStart = desiredSectionStart;
      centerSlotMain = std::min(centerNaturalMain, contentMainEnd - centerSlotStart);
      centerSectionOffset = 0.0F;
    } else {
      centerSlotMain = std::min(contentMainSpan, centerNaturalMain);
      centerSlotStart = contentMainStart + std::max(0.0F, std::round((contentMainSpan - centerSlotMain) * 0.5F));
      centerSectionOffset = std::round((centerSlotMain - centerNaturalMain) * 0.5F);
    }
    // Whole pixels for the end slot too: sections can be fractionally wide at bar scales like 1.05.
    const float centerSlotEnd = std::ceil(centerSlotStart + centerSlotMain);
    float startSlotMain;
    float endSlotMain;
    if (!instance.centerWidgets.empty()) {
      startSlotMain = std::max(0.0F, centerSlotStart - contentMainStart);
      endSlotMain = std::max(0.0F, contentMainEnd - centerSlotEnd);
      configureSlot(instance.startSlot, contentMainStart, startSlotMain);
      configureSlot(instance.centerSlot, centerSlotStart, centerSlotMain);
      configureSlot(instance.endSlot, centerSlotEnd, endSlotMain);
    } else {
      // Allow start/end sections to take the full width if center is empty
      const float startNaturalMain = isVertical ? instance.startSection->height() : instance.startSection->width();
      const float endNaturalMain = isVertical ? instance.endSection->height() : instance.endSection->width();

      // Prioritize end section, because control center is likely to be there, and we don't
      // want it to be clipped by a super long start section, so the user loses access to settings.
      endSlotMain = std::min(std::ceil(endNaturalMain), contentMainSpan);
      startSlotMain = std::min(startNaturalMain, contentMainSpan - endSlotMain);
      // With no center lane, expanding lanes split what the two leave free.
      const bool startExpands = laneExpands(instance.startSection);
      const bool endExpands = laneExpands(instance.endSection);
      if (startExpands || endExpands) {
        const float spare = std::max(0.0F, contentMainSpan - startSlotMain - endSlotMain);
        const float share = startExpands && endExpands ? std::floor(spare * 0.5F) : spare;
        startSlotMain += startExpands ? share : 0.0F;
        endSlotMain += endExpands ? share : 0.0F;
      }
      configureSlot(instance.startSlot, contentMainStart, startSlotMain);
      configureSlot(instance.centerSlot, contentMainStart + startSlotMain, 0.0F);
      configureSlot(instance.endSlot, contentMainEnd - endSlotMain, endSlotMain);
    }

    stretchLaneToSlot(instance.startSection, startSlotMain);
    stretchLaneToSlot(instance.endSection, endSlotMain);

    if (isVertical) {
      instance.startSection->setPosition(std::round((slotCross - instance.startSection->width()) * 0.5F), 0.0F);
      instance.centerSection->setPosition(
          std::round((slotCross - instance.centerSection->width()) * 0.5F), centerSectionOffset
      );
      instance.endSection->setPosition(
          std::round((slotCross - instance.endSection->width()) * 0.5F),
          std::floor(endSlotMain - instance.endSection->height())
      );
    } else {
      instance.startSection->setPosition(0.0F, std::round((slotCross - instance.startSection->height()) * 0.5F));
      instance.centerSection->setPosition(
          centerSectionOffset, std::round((slotCross - instance.centerSection->height()) * 0.5F)
      );
      instance.endSection->setPosition(
          std::floor(endSlotMain - instance.endSection->width()),
          std::round((slotCross - instance.endSection->height()) * 0.5F)
      );
    }

    applyBarWidgetHitTargets(instance.startSection, instance.startSlot, isVertical);
    applyBarWidgetHitTargets(instance.startSection, instance.startSlot, isVertical);
    applyBarWidgetHitTargets(instance.centerSection, instance.centerSlot, isVertical);
    applyBarWidgetHitTargets(instance.endSection, instance.endSlot, isVertical);
    extendCapsuleHitTargets(instance.startCapsuleRuns, isVertical, instance.barConfig.widgetCapsulePadding);
    extendCapsuleHitTargets(instance.centerCapsuleRuns, isVertical, instance.barConfig.widgetCapsulePadding);
    extendCapsuleHitTargets(instance.endCapsuleRuns, isVertical, instance.barConfig.widgetCapsulePadding);

    // Ghost pills for capsule-less widgets: positioned on the bar-level underlay with the
    // metrics an enabled capsule would have (capsuleCross across the bar, capsule padding
    // along it). Runs after sections are positioned so absolute coordinates are final; the
    // widget's hit target is widened to match the pill.
    if (instance.hoverUnderlay != nullptr) {
      float underlayX = 0.0F;
      float underlayY = 0.0F;
      Node::absolutePosition(instance.hoverUnderlay, underlayX, underlayY);
      auto placeGhostPills = [&](std::vector<std::unique_ptr<Widget>>& widgets) {
        for (auto& widget : widgets) {
          Box* box = widget->barHoverBox();
          Node* root = widget->outerNode();
          if (box == nullptr || root == nullptr || widget->barCapsuleShell() != nullptr) {
            continue;
          }
          if (!root->visible() || !root->participatesInLayout()) {
            box->setSize(0.0F, 0.0F);
            continue;
          }
          float rootX = 0.0F;
          float rootY = 0.0F;
          Node::absolutePosition(root, rootX, rootY);
          rootX -= underlayX;
          rootY -= underlayY;
          const float mainExtent = isVertical ? root->height() : root->width();
          const float pad = mainExtent > 0.5F ? widget->barCapsuleSpec().padding * widget->contentScale() : 0.0F;
          const float hoverW = isVertical ? capsuleCross : root->width() + 2.0F * pad;
          const float hoverH = isVertical ? root->height() + 2.0F * pad : capsuleCross;
          box->setPosition(
              isVertical ? rootX + (root->width() - capsuleCross) * 0.5F : rootX - pad,
              isVertical ? rootY - pad : rootY + (root->height() - capsuleCross) * 0.5F
          );
          box->setSize(hoverW, hoverH);
          box->setRadius(widget->resolvedBarCapsuleRadius(hoverW, hoverH));
          if (auto* area = dynamic_cast<InputArea*>(root)) {
            auto outset = area->hitTestOutset();
            if (isVertical) {
              outset.top += pad;
              outset.bottom += pad;
            } else {
              outset.left += pad;
              outset.right += pad;
            }
            area->setHitTestOutset(outset);
          }
        }
      };
      placeGhostPills(instance.startWidgets);
      placeGhostPills(instance.centerWidgets);
      placeGhostPills(instance.endWidgets);

      auto placeGroupHoverPills = [&](std::vector<BarCapsuleRun>& runs) {
        for (auto& run : runs) {
          if (run.container == nullptr || run.shell == nullptr) {
            continue;
          }
          float shellX = 0.0F;
          float shellY = 0.0F;
          Node::absolutePosition(run.shell, shellX, shellY);
          shellX -= underlayX;
          shellY -= underlayY;
          const float shellMainStart = isVertical ? shellY : shellX;
          const Widget* radiusSource = !run.widgets.empty() ? run.widgets.front() : nullptr;
          for (Widget* widget : run.widgets) {
            Node* root = widget != nullptr ? widget->outerNode() : nullptr;
            Box* box = widget != nullptr ? widget->barHoverBox() : nullptr;
            if (box != nullptr
                && (root == nullptr || !root->visible() || !root->participatesInLayout() || !root->hitTestVisible())) {
              box->setSize(0.0F, 0.0F);
            }
          }

          const auto laidOut = capsuleMemberSlices(run, isVertical, instance.barConfig.widgetCapsulePadding);
          for (const auto& member : laidOut) {
            Widget* widget = run.widgets[member.widgetIndex];
            Box* box = widget->barHoverBox();
            if (box == nullptr) {
              continue;
            }

            const float rootX = shellX + member.x;
            const float rootY = shellY + member.y;
            const float mainStart = shellMainStart + member.sliceStart;
            const float mainEnd = shellMainStart + member.sliceEnd;
            const float mainExtent = std::max(0.0F, mainEnd - mainStart);
            const float hoverW = isVertical ? capsuleCross : mainExtent;
            const float hoverH = isVertical ? mainExtent : capsuleCross;
            box->setPosition(
                isVertical ? rootX + (member.width - capsuleCross) * 0.5F : mainStart,
                isVertical ? mainStart : rootY + (member.height - capsuleCross) * 0.5F
            );
            box->setSize(hoverW, hoverH);
            box->setRadius(
                radiusSource != nullptr ? radiusSource->resolvedBarCapsuleRadius(hoverW, hoverH)
                                        : widget->resolvedBarCapsuleRadius(hoverW, hoverH)
            );
          }
        }
      };
      placeGroupHoverPills(instance.startCapsuleRuns);
      placeGroupHoverPills(instance.centerCapsuleRuns);
      placeGroupHoverPills(instance.endCapsuleRuns);
    }
    if (screenEdgeClick) {
      auto extendHitTestOutsetToScreenEdge = [&](Node* node, bool start) {
        if (node == nullptr) {
          return;
        }
        auto hitTestOutset = node->hitTestOutset();
        if (start) {
          if (isVertical) {
            hitTestOutset.top += paddingInsideSection;
          } else {
            hitTestOutset.left += paddingInsideSection;
          }
        } else {
          if (isVertical) {
            hitTestOutset.bottom += paddingInsideSection;
          } else {
            hitTestOutset.right += paddingInsideSection;
          }
        }
        node->setHitTestOutset(hitTestOutset);
      };
      if (!instance.startWidgets.empty()) {
        auto* widget = instance.startWidgets.front().get();
        extendHitTestOutsetToScreenEdge(widget->outerNode(), true);
        extendHitTestOutsetToScreenEdge(widget->root(), true);
      }
      if (!instance.endWidgets.empty()) {
        auto* widget = instance.endWidgets.back().get();
        extendHitTestOutsetToScreenEdge(widget->outerNode(), false);
        extendHitTestOutsetToScreenEdge(widget->root(), false);
      }
    }
  }

  void tickWidgets(std::vector<std::unique_ptr<Widget>>& widgets, float deltaMs) {
    for (auto& widget : widgets) {
      if (widget != nullptr && widget->needsFrameTick()) {
        widget->onFrameTick(deltaMs);
      }
    }
  }

  bool widgetsNeedFrameTick(const std::vector<std::unique_ptr<Widget>>& widgets) {
    return std::ranges::any_of(widgets, [](const auto& widget) {
      return widget != nullptr && widget->needsFrameTick();
    });
  }

  // Walks up from the hovered area to the bar widget that owns it, if any.
  Widget* widgetFromHoveredArea(BarInstance& instance, InputArea* hoveredArea) {
    for (const Node* node = hoveredArea; node != nullptr; node = node->parent()) {
      if (auto it = instance.widgetByRoot.find(node); it != instance.widgetByRoot.end()) {
        return it->second;
      }
    }
    return nullptr;
  }

  // An accordion run wants to be expanded while one of its widgets is hovered or, once it has started
  // unfolding, while the pointer stays anywhere over its capsule (gaps and padding included).
  bool accordionRunWantsExpansion(const BarInstance& instance, const BarCapsuleRun& run, const Widget* target) {
    if (target != nullptr && std::ranges::contains(run.widgets, target)) {
      return true;
    }
    return (run.accordionExpanded || run.accordionProgress > 0.0F)
        && instance.pointerInside
        && pointInsideNode(run.shell, instance.lastPointerSx, instance.lastPointerSy);
  }

  // The area the tooltip manager may show a tooltip for: none when the owning widget disables tooltips.
  InputArea* tooltipAreaForHover(BarInstance& instance, InputArea* hoveredArea) {
    const Widget* owner = widgetFromHoveredArea(instance, hoveredArea);
    return owner != nullptr && !owner->showsTooltip() ? nullptr : hoveredArea;
  }

  bool widgetsWantSecondTicks(const std::vector<std::unique_ptr<Widget>>& widgets) {
    return std::ranges::any_of(widgets, [](const auto& widget) {
      return widget != nullptr && widget->wantsSecondTicks();
    });
  }

} // namespace

Bar::Bar() = default;

bool Bar::initialize(const BarServices& services) {
  m_platform = &services.platform;
  m_config = &services.config;
  m_notifications = services.notifications;
  m_tray = services.tray;
  m_audio = services.audio;
  m_easyEffects = services.easyEffects;
  m_upower = services.upower;
  m_sysmon = services.sysmon;
  m_powerProfiles = services.powerProfiles;
  m_network = services.network;
  m_modem = services.modem;
  m_externalIp = services.externalIp;
  m_idleInhibitor = services.idleInhibitor;
  m_mpris = services.mpris;
  m_audioSpectrum = services.audioSpectrum;
  m_httpClient = services.httpClient;
  m_weatherService = services.weather;
  m_renderContext = services.renderContext;
  m_asyncTextures = services.asyncTextures;
  if (m_renderContext != nullptr) {
    m_notchSinkPopup = std::make_unique<ContextMenuPopup>(m_platform->wayland(), *m_renderContext);
    m_notchSourcePopup = std::make_unique<ContextMenuPopup>(m_platform->wayland(), *m_renderContext);
    m_notchBluetoothPopup = std::make_unique<ContextMenuPopup>(m_platform->wayland(), *m_renderContext);
    m_notchConvertPopup = std::make_unique<ContextMenuPopup>(m_platform->wayland(), *m_renderContext);
  }
  m_nightLight = services.nightLight;
  m_themeService = services.theme;
  m_bluetooth = services.bluetooth;
  if (m_bluetooth != nullptr) {
    m_bluetooth->setStateCallback([this](const BluetoothState& /*state*/, BluetoothStateChangeOrigin /*origin*/) {
      for (auto& inst : m_instances) {
        inst->notchDashboard.needsBluetoothRefresh = true;
      }
    });
    m_bluetooth->setDevicesCallback([this](const std::vector<BluetoothDeviceInfo>& /*devices*/) {
      for (auto& inst : m_instances) {
        inst->notchDashboard.needsBluetoothRefresh = true;
      }
    });
  }
  m_brightness = services.brightness;
  m_lockKeys = services.lockKeys;
  m_clipboard = services.clipboard;
  m_fileWatcher = services.fileWatcher;
  m_screenshots = services.screenshots;
  m_scriptApi = services.scriptApi;

  // Shelf staging directory: ~/.local/share/noctalia/shelf/
  if (const char* xdgData = std::getenv("XDG_DATA_HOME"); xdgData != nullptr && *xdgData != '\0') {
    m_shelfDir = std::filesystem::path(xdgData) / "noctalia" / "shelf";
  } else if (const char* home = std::getenv("HOME"); home != nullptr) {
    m_shelfDir = std::filesystem::path(home) / ".local" / "share" / "noctalia" / "shelf";
  } else {
    m_shelfDir = "/tmp/noctalia-shelf";
  }
  std::error_code ec;
  std::filesystem::create_directories(m_shelfDir, ec);

  m_widgetFactory = std::make_unique<WidgetFactory>(services);

  m_lastBars = m_config->config().bars;
  m_lastWidgets = m_config->config().widgets;
  m_lastShadow = m_config->config().shell.shadow;
  m_lastPlugins = m_config->config().plugins;
  m_config->addReloadCallback(
      [this] {
        const auto& cfg = m_config->config();
        if (cfg.bars == m_lastBars
            && cfg.widgets == m_lastWidgets
            && cfg.shell.shadow == m_lastShadow
            && cfg.plugins == m_lastPlugins) {
          return;
        }
        reload();
      },
      "bar"
  );

  // Route Wayland wl_data_device drag-and-drop events onto the notch surface so files dragged
  // from a file manager onto the bar are staged into the Shelf tab.
  {
    std::weak_ptr<bool> guard = m_shelfAlive;
    m_platform->wayland().setDataDeviceEventCallback(
        [this, guard](const WaylandSeat::DataDeviceEventInfo& info) {
          if (auto g = guard.lock(); g) {
            this->handleNotchDataDeviceEvent(
                info.surface, static_cast<ShelfDragEvent>(info.type), info.offer, info.serial, info.sx, info.sy);
          }
        });
  }

  return true;
}

BarServices Bar::services() const {
  return {
      .platform = *m_platform,
      .config = *m_config,
      .notifications = m_notifications,
      .tray = m_tray,
      .audio = m_audio,
      .easyEffects = m_easyEffects,
      .upower = m_upower,
      .sysmon = m_sysmon,
      .powerProfiles = m_powerProfiles,
      .network = m_network,
      .modem = m_modem,
      .externalIp = m_externalIp,
      .idleInhibitor = m_idleInhibitor,
      .mpris = m_mpris,
      .audioSpectrum = m_audioSpectrum,
      .httpClient = m_httpClient,
      .weather = m_weatherService,
      .renderContext = m_renderContext,
      .nightLight = m_nightLight,
      .theme = m_themeService,
      .bluetooth = m_bluetooth,
      .brightness = m_brightness,
      .lockKeys = m_lockKeys,
      .clipboard = m_clipboard,
      .fileWatcher = m_fileWatcher,
      .screenshots = m_screenshots,
      .scriptApi = m_scriptApi,
  };
}

void Bar::onSecondTick() {
  // Without a widget that renders seconds, a full bar update once a minute is
  // enough, so skip the other 59 ticks instead of re-laying out every surface.
  const auto minute = std::chrono::floor<std::chrono::minutes>(std::chrono::system_clock::now());
  const bool minuteChanged = minute != m_lastTickMinute;
  m_lastTickMinute = minute;
  for (auto& inst : m_instances) {
    if (inst->surface == nullptr) {
      continue;
    }
    if (!minuteChanged && !instanceWantsSecondTicks(*inst)) {
      continue;
    }
    inst->surface->requestUpdate();
  }
}

void Bar::reload() {
  noctalia::profiling::ScopedTimer t(kLog, "bar: reload (all instances)");
  kLog.info("reloading config");
  const auto previousBars = m_lastBars;
  const auto previousShadow = m_lastShadow;
  const bool recreateForOrder = barSurfaceOrderRequiresRecreate(previousBars, m_config->config().bars);
  m_lastBars = m_config->config().bars;
  m_lastWidgets = m_config->config().widgets;
  m_lastShadow = m_config->config().shell.shadow;
  m_lastPlugins = m_config->config().plugins;
  m_widgetFactory = std::make_unique<WidgetFactory>(services());

  if (recreateForOrder) {
    kLog.info("bar order changed; recreating layer-shell surfaces");
    closeAllInstances();
    if (wl_display_roundtrip(m_platform->display()) < 0) {
      const int roundtripErrno = errno;
      kLog.error(
          "Wayland roundtrip failed after destroying bar surfaces for order change: {}",
          m_platform->wayland().describeDisplayError(roundtripErrno)
      );
    }
    syncInstances();
    return;
  }

  // Look up new bar configs by name.
  std::unordered_map<std::string, std::pair<const BarConfig*, std::size_t>> newBarsByName;
  newBarsByName.reserve(m_lastBars.size());
  for (std::size_t i = 0; i < m_lastBars.size(); ++i) {
    newBarsByName[m_lastBars[i].name] = {&m_lastBars[i], i};
  }

  // Exclusive-zone geometry on an output depends on the order its bar surfaces are
  // created: bars on the same edge stack in creation order, and bars on adjacent
  // edges (e.g. top + left) compete for the shared corner the same way. Rebuilding
  // one bar's surface in place while recreating another would commit them out of
  // config order and reshuffle that geometry. So if any bar on an output needs a
  // surface recreate, recreate every bar on that output — syncInstances rebuilds
  // them in config order. Scoped per output so other monitors are untouched.
  const auto needsSurfaceRecreate = [&](const BarInstance& inst) -> bool {
    auto it = newBarsByName.find(inst.barConfig.name);
    if (it == newBarsByName.end()) {
      return true;
    }
    const auto& outputs = m_platform->outputs();
    auto outIt = std::ranges::find(outputs, inst.outputName, &WaylandOutput::name);
    if (outIt == outputs.end()) {
      return true;
    }
    auto resolved = ConfigService::resolveForOutput(*it->second.first, *outIt);
    if (!resolved.enabled) {
      return true;
    }
    return !barConfigSurfaceFieldsEqual(inst.barConfig, resolved, previousShadow, m_lastShadow);
  };
  std::unordered_set<std::uint32_t> outputsNeedingRecreate;
  for (const auto& instUp : m_instances) {
    if (needsSurfaceRecreate(*instUp)) {
      outputsNeedingRecreate.insert(instUp->outputName);
    }
  }

  // For each existing instance, decide whether to rebuild contents in place
  // (surface preserved → no exclusive-zone churn) or destroy (will be recreated
  // by syncInstances below). Any bar on an output flagged above is destroyed so the
  // whole output is rebuilt in config order.
  bool destroyedAny = false;
  std::erase_if(m_instances, [&](const std::unique_ptr<BarInstance>& instUp) {
    auto& inst = *instUp;
    auto it = newBarsByName.find(inst.barConfig.name);
    auto destroy = [&] {
      if (inst.surface != nullptr) {
        m_surfaceMap.erase(inst.surface->wlSurface());
      }
      if (m_hoveredInstance == &inst) {
        m_hoveredInstance = nullptr;
      }
      destroyedAny = true;
      return true;
    };
    if (outputsNeedingRecreate.contains(inst.outputName)) {
      return destroy();
    }
    if (it == newBarsByName.end()) {
      return destroy();
    }

    const auto& outputs = m_platform->outputs();
    auto outIt = std::ranges::find(outputs, inst.outputName, &WaylandOutput::name);
    if (outIt == outputs.end()) {
      return destroy();
    }

    auto resolved = ConfigService::resolveForOutput(*it->second.first, *outIt);
    if (!resolved.enabled) {
      return destroy();
    }

    inst.barIndex = it->second.second;
    rebuildInstanceContents(inst, resolved);
    return false;
  });

  // Drain pending Wayland events for the just-destroyed surfaces before
  // creating new ones. Without this, the roundtrip inside LayerSurface::initialize
  // reads stale closures for dead proxies, which libwayland drops without freeing.
  if (destroyedAny && wl_display_roundtrip(m_platform->display()) < 0) {
    const int roundtripErrno = errno;
    kLog.error(
        "Wayland roundtrip failed after destroying stale bar surfaces: {}",
        m_platform->wayland().describeDisplayError(roundtripErrno)
    );
  }

  syncInstances();
}

void Bar::closeAllInstances() {
  m_surfaceMap.clear();
  m_hoveredInstance = nullptr;
  m_instances.clear();
}

void Bar::onOutputChange() { syncInstances(); }

void Bar::onWorkspaceChanged() {
  if (m_platform == nullptr || m_overlayDisplaySuppressed) {
    return;
  }

  bool anyChanged = false;
  for (const auto& output : m_platform->outputs()) {
    const std::string activeId = activeWorkspaceId(m_platform->workspaces(output.output));
    if (activeId.empty()) {
      continue;
    }

    auto& last = m_lastActiveWorkspaceByOutput[output.name];
    if (!last.empty() && last != activeId) {
      m_pendingWorkspaceRevealOutputs.insert(output.name);
      anyChanged = true;
    }
    last = activeId;
  }

  if (anyChanged) {
    m_workspaceRevealDebounce.start(kWorkspaceRevealDebounce, [this] { applyPendingWorkspaceReveal(); });
  }
  scheduleSmartAutoHideReevaluation();
}

void Bar::scheduleSmartAutoHideReevaluation() {
  if (m_smartAutoHideReevalQueued) {
    return;
  }
  m_smartAutoHideReevalQueued = true;
  DeferredCall::callLater([this] {
    m_smartAutoHideReevalQueued = false;
    reevaluateSmartAutoHide();
  });
}

void Bar::reevaluateSmartAutoHide() {
  if (m_platform == nullptr || m_overlayDisplaySuppressed) {
    return;
  }

  for (const auto& instanceUp : m_instances) {
    BarInstance* instance = instanceUp.get();
    if (instance == nullptr
        || !instance->barConfig.enabled
        || !instance->barConfig.smartAutoHide
        || instance->surface == nullptr) {
      continue;
    }

    const bool wantsPinned = smartAutoHideWantsPinnedVisible(*m_platform, instance->output);
    const bool pinnedChanged = wantsPinned != instance->smartAutoHidePinnedVisible;
    instance->smartAutoHidePinnedVisible = wantsPinned;

    const bool suppressAutoHide =
        (m_autoHideSuppressionCallback != nullptr) ? m_autoHideSuppressionCallback(*instance) : false;

    bool needsRedraw = pinnedChanged;
    if (wantsPinned) {
      if (instance->hideOpacity < 1.0F || pinnedChanged) {
        revealAutoHideBar(*instance);
        syncBarAutoHideInputRegion(*instance);
        syncBarSurfaceChrome(*instance);
        needsRedraw = true;
      }
    } else if (
        !instance->pointerInside
        && instance->attachedPopupCount == 0
        && !suppressAutoHide
        && (instance->hideOpacity > 0.0F || pinnedChanged)
        && (!instance->barConfig.showOnWorkspaceSwitch || !isWorkspacePeekActive())
    ) {
      startHideFadeOut(*instance);
      needsRedraw = true;
    }

    if (needsRedraw && instance->surface != nullptr) {
      instance->surface->requestRedraw();
    }
  }
}

bool Bar::isWorkspacePeekActive() const noexcept {
  return m_workspaceRevealDebounce.active() || m_workspacePeekHideTimer.active();
}

void Bar::applyPendingWorkspaceReveal() {
  if (m_platform == nullptr) {
    return;
  }

  const auto pendingOutputs = std::move(m_pendingWorkspaceRevealOutputs);
  m_pendingWorkspaceRevealOutputs.clear();

  std::vector<BarInstance*> peeked;
  peeked.reserve(m_instances.size());
  for (const std::uint32_t outputName : pendingOutputs) {
    for (const auto& instanceUp : m_instances) {
      auto* instance = instanceUp.get();
      if (instance == nullptr
          || instance->outputName != outputName
          || !instance->barConfig.enabled
          || !instance->barConfig.isAutoHideEnabled()
          || !instance->barConfig.showOnWorkspaceSwitch
          || instance->surface == nullptr) {
        continue;
      }

      revealAutoHideBar(*instance);
      if (instance->pointerInside) {
        continue;
      }
      const bool suppressAutoHide =
          (m_autoHideSuppressionCallback != nullptr) ? m_autoHideSuppressionCallback(*instance) : false;
      if (!suppressAutoHide) {
        peeked.push_back(instance);
      }
    }
  }

  if (peeked.empty()) {
    return;
  }

  m_workspacePeekHideTimer.start(kWorkspacePeekHold, [this, peeked = std::move(peeked)] {
    for (BarInstance* instance : peeked) {
      if (instance == nullptr || !instance->barConfig.isAutoHideEnabled() || instance->pointerInside) {
        continue;
      }
      if (instance->barConfig.smartAutoHide && instance->smartAutoHidePinnedVisible) {
        continue;
      }
      const bool suppressAutoHide =
          (m_autoHideSuppressionCallback != nullptr) ? m_autoHideSuppressionCallback(*instance) : false;
      if (!suppressAutoHide) {
        startHideFadeOut(*instance, true);
      }
    }
  });
}

void Bar::refresh() {
  for (auto& inst : m_instances) {
    if (inst->surface != nullptr) {
      inst->surface->requestUpdate();
      if (inst->animations.hasActive() || instanceNeedsFrameTick(*inst)) {
        inst->surface->requestRedraw();
      }
    }
  }
}

void Bar::requestRedraw() {
  for (auto& inst : m_instances) {
    if (inst->surface != nullptr) {
      inst->surface->requestRedraw();
    }
  }
}

void Bar::requestLayout() {
  for (auto& inst : m_instances) {
    if (inst->surface != nullptr) {
      inst->surface->requestLayout();
    }
  }
}

void Bar::setAutoHideSuppressionCallback(std::function<bool(const BarInstance&)> callback) {
  m_autoHideSuppressionCallback = std::move(callback);
}

void Bar::reevaluateAutoHide() {
  for (const auto& instance : m_instances) {
    if (instance == nullptr
        || !barPointerHideAllowed(*instance)
        || instance->pointerInside
        || instance->attachedPopupCount > 0) {
      continue;
    }
    const bool suppressAutoHide =
        (m_autoHideSuppressionCallback != nullptr) ? m_autoHideSuppressionCallback(*instance) : false;
    if (suppressAutoHide || instance->hideOpacity <= 0.001F) {
      continue;
    }
    startHideFadeOut(*instance);
  }
}

void Bar::rearmTooltipForHoveredWidget() {
  if (m_hoveredInstance == nullptr || !m_hoveredInstance->pointerInside) {
    return;
  }
  auto* hovered = m_hoveredInstance->inputDispatcher.hoveredArea();
  if (hovered == nullptr || m_hoveredInstance->surface == nullptr) {
    return;
  }
  // Same path a real hover takes, so the usual show delay still applies — the
  // tooltip must not blink into existence the instant the panel disappears.
  TooltipManager::instance().onBarHoverChange(
      tooltipAreaForHover(*m_hoveredInstance, hovered), m_hoveredInstance->surface->layerSurface(),
      m_hoveredInstance->output
  );
}

void Bar::reevaluateAutoHideAfterPopup() {
  for (const auto& instance : m_instances) {
    if (instance == nullptr || instance->surface == nullptr) {
      continue;
    }
    wl_surface* const surface = instance->surface->wlSurface();
    instance->pointerInside = m_platform != nullptr
        && surface != nullptr
        && m_platform->hasPointerPosition()
        && m_platform->lastPointerSurface() == surface;
    if (instance->pointerInside) {
      instance->lastPointerSx = static_cast<float>(m_platform->lastPointerX());
      instance->lastPointerSy = static_cast<float>(m_platform->lastPointerY());
      instance->inputDispatcher.pointerEnter(
          instance->lastPointerSx, instance->lastPointerSy, m_platform->lastInputSerial()
      );
      m_hoveredInstance = instance.get();
    } else {
      instance->inputDispatcher.pointerLeave();
      if (m_hoveredInstance == instance.get()) {
        m_hoveredInstance = nullptr;
      }
    }
    instance->surface->requestRedraw();
  }
  reevaluateAutoHide();
}

bool Bar::isRunning() const noexcept {
  return std::ranges::any_of(m_instances, [](const auto& inst) { return inst->surface && inst->surface->isRunning(); });
}

bool Bar::instanceEffectivelyVisible(const BarInstance& instance) const noexcept {
  if (barSupportsSlideBehavior(instance.barConfig)) {
    return instance.hideOpacity > 0.5F;
  }
  return instance.slideRoot == nullptr || instance.hideOpacity > 0.5F;
}

bool Bar::instanceAcceptsPointerInput(const BarInstance& instance) const noexcept {
  return barSupportsSlideBehavior(instance.barConfig) || !instance.ipcLayoutReleased;
}

bool Bar::isVisible() const noexcept {
  return std::ranges::any_of(m_instances, [this](const auto& inst) { return instanceEffectivelyVisible(*inst); });
}

void Bar::clearInstancePointerState(BarInstance& instance) {
  instance.pointerInside = false;
  instance.inputDispatcher.pointerLeave();
  if (m_hoveredInstance == &instance) {
    m_hoveredInstance = nullptr;
  }
}

void Bar::setInstanceIpcVisible(BarInstance& instance, bool visible) {
  if (instance.surface == nullptr) {
    return;
  }
  if (barSupportsSlideBehavior(instance.barConfig)) {
    if (visible) {
      revealAutoHideBar(instance);
    } else {
      startHideFadeOut(instance, true);
    }
    return;
  }
  if (instance.slideRoot == nullptr) {
    return;
  }
  instance.animations.cancelForOwner(instance.slideRoot);
  instance.slideRoot->setOpacity(1.0F);
  if (!visible) {
    clearInstancePointerState(instance);
  }
  const float current = instance.hideOpacity;
  const float target = visible ? 1.0F : 0.0F;
  instance.animations.animate(
      current, target, Style::animNormal, visible ? Easing::EaseOutCubic : Easing::EaseInQuad,
      [inst = &instance, this](float v) {
        inst->hideOpacity = v;
        syncBarSlideLayerTransform(*inst);
        syncBarSurfaceChrome(*inst);
      },
      [inst = &instance, this] {
        syncBarSlideLayerTransform(*inst);
        syncBarAutoHideInputRegion(*inst);
        syncBarSurfaceChrome(*inst);
        if (inst->surface != nullptr) {
          inst->surface->requestRedraw();
        }
      },
      instance.slideRoot
  );
  syncBarAutoHideInputRegion(instance);
  syncBarSurfaceChrome(instance);
  instance.surface->requestRedraw();
}

void Bar::applyIpcVisibility(bool visible) {
  for (const auto& instance : m_instances) {
    if (instance == nullptr) {
      continue;
    }
    setInstanceIpcVisible(*instance, visible);
    syncBarSurfaceChrome(*instance);
  }
  syncIdleInhibitorAnchors();
}

void Bar::syncIdleInhibitorAnchors() {
  if (m_idleInhibitor != nullptr) {
    m_idleInhibitor->resyncAnchorSurfaces();
  }
}

bool Bar::barContentVisuallyShown(const BarInstance& instance) const noexcept {
  constexpr float kShownThreshold = 0.02F;
  if (barSupportsSlideBehavior(instance.barConfig)) {
    return instance.hideOpacity > kShownThreshold;
  }
  return instance.slideRoot == nullptr || instance.hideOpacity > kShownThreshold;
}

bool Bar::shouldReserveExclusiveZone(const BarInstance& instance) const noexcept {
  return barShouldReserveExclusiveZone(
      instance.barConfig, instance.ipcLayoutReleased, barContentVisuallyShown(instance)
  );
}

void Bar::syncBarExclusiveZone(BarInstance& instance) {
  if (instance.surface == nullptr || m_config == nullptr) {
    return;
  }
  const std::int32_t zone = instance.isNotchMode
      ? -1
      : (shouldReserveExclusiveZone(instance) ? reservedBarExclusiveZone(instance.barConfig,
                                                                          m_config->config().shell.shadow)
                                              : 0);
  instance.surface->setExclusiveZone(zone);
}

void Bar::syncBarSurfaceChrome(BarInstance& instance) {
  syncBarExclusiveZone(instance);
  applyBarCompositorBlur(instance);
}

std::optional<LayerPopupParentContext> Bar::popupParentContextForSurface(wl_surface* surface) const noexcept {
  auto* instance = instanceForSurface(surface);
  if (instance == nullptr || instance->surface == nullptr) {
    return std::nullopt;
  }

  auto* layerSurface = instance->surface->layerSurface();
  const auto width = instance->surface->width();
  const auto height = instance->surface->height();
  if (layerSurface == nullptr || width == 0 || height == 0) {
    return std::nullopt;
  }

  return LayerPopupParentContext{
      .surface = instance->surface->wlSurface(),
      .attach = LayerShell::popupAttach(layerSurface),
      .output = instance->output,
      .width = width,
      .height = height,
  };
}

std::optional<LayerPopupParentContext> Bar::preferredPopupParentContext(wl_output* output) const noexcept {
  BarInstance* instance = instanceForOutput(output);
  if (instance == nullptr && !m_instances.empty()) {
    instance = m_instances.front().get();
  }
  return instance != nullptr && instance->surface != nullptr
      ? popupParentContextForSurface(instance->surface->wlSurface())
      : std::nullopt;
}

std::vector<InputRect> Bar::surfaceRectsForOutput(wl_output* output) const {
  std::vector<InputRect> rects;
  if (m_platform == nullptr || output == nullptr) {
    return rects;
  }

  const WaylandOutput* wlOutput = m_platform->findOutputByWl(output);
  if (wlOutput == nullptr) {
    return rects;
  }
  if (!wlOutput->hasUsableGeometry()) {
    return rects;
  }
  const std::int32_t outputW = wlOutput->effectiveLogicalWidth();
  const std::int32_t outputH = wlOutput->effectiveLogicalHeight();

  for (const auto& instance : m_instances) {
    if (instance == nullptr || instance->output != output || instance->surface == nullptr) {
      continue;
    }
    if (!instanceAcceptsPointerInput(*instance)) {
      continue;
    }
    const auto* surface = instance->surface.get();
    const std::uint32_t anchor = surface->anchor();
    const bool aTop = (anchor & LayerShellAnchor::Top) != 0;
    const bool aBottom = (anchor & LayerShellAnchor::Bottom) != 0;
    const bool aLeft = (anchor & LayerShellAnchor::Left) != 0;
    const bool aRight = (anchor & LayerShellAnchor::Right) != 0;
    const std::int32_t mTop = surface->marginTop();
    const std::int32_t mRight = surface->marginRight();
    const std::int32_t mBottom = surface->marginBottom();
    const std::int32_t mLeft = surface->marginLeft();
    // surface->width()/height() may be 0 before configure; fall back to BarConfig
    // thickness so we still publish a sensible exclusion for fresh surfaces.
    const auto surfW = static_cast<std::int32_t>(surface->width());
    const auto surfH = static_cast<std::int32_t>(surface->height());

    std::int32_t rectW = surfW;
    std::int32_t rectH = surfH;
    std::int32_t rectX = 0;
    std::int32_t rectY = 0;

    if (aLeft && aRight) {
      rectW = std::max(0, outputW - mLeft - mRight);
      rectX = mLeft;
    } else if (aRight) {
      rectX = std::max(0, outputW - mRight - rectW);
    } else {
      rectX = mLeft;
    }

    if (aTop && aBottom) {
      rectH = std::max(0, outputH - mTop - mBottom);
      rectY = mTop;
    } else if (aBottom) {
      rectY = std::max(0, outputH - mBottom - rectH);
    } else {
      rectY = mTop;
    }

    if (rectW > 0 && rectH > 0) {
      rects.push_back(InputRect{rectX, rectY, rectW, rectH});
    }
  }

  return rects;
}

std::vector<wl_surface*> Bar::allBarSurfaces() const {
  std::vector<wl_surface*> surfaces;
  surfaces.reserve(m_instances.size());
  for (const auto& instance : m_instances) {
    if (instance != nullptr && instance->surface != nullptr && instanceAcceptsPointerInput(*instance)) {
      if (wl_surface* s = instance->surface->wlSurface(); s != nullptr) {
        surfaces.push_back(s);
      }
    }
  }
  return surfaces;
}

std::vector<wl_surface*> Bar::caffeineAnchorSurfaces() const {
  std::vector<wl_surface*> surfaces;
  surfaces.reserve(m_instances.size());
  for (const auto& instance : m_instances) {
    if (instance == nullptr || instance->surface == nullptr || !instanceAcceptsPointerInput(*instance)) {
      continue;
    }
    if (!barContentVisuallyShown(*instance)) {
      continue;
    }
    if (wl_surface* s = instance->surface->wlSurface(); s != nullptr) {
      surfaces.push_back(s);
    }
  }
  return surfaces;
}

bool Bar::canAttachPanelToBar(wl_output* output, std::string_view barName) const noexcept {
  const BarInstance* instance = instanceForBar(output, barName);
  if (instance == nullptr || instance->surface == nullptr || !instance->barConfig.enabled) {
    return false;
  }
  return barSupportsSlideBehavior(instance->barConfig) || instanceEffectivelyVisible(*instance);
}

std::optional<BarConfig> Bar::configForBar(wl_output* output, std::string_view barName) const {
  const BarInstance* instance = instanceForBar(output, barName);
  if (instance == nullptr || !instance->barConfig.enabled) {
    return std::nullopt;
  }
  return instance->barConfig;
}

LayerShellLayer Bar::highestLayerForOutput(wl_output* output) const noexcept {
  LayerShellLayer highest = LayerShellLayer::Top;
  for (const auto& instance : m_instances) {
    if (instance->output != output || !instance->barConfig.enabled) {
      continue;
    }
    const LayerShellLayer layer = layerShellLayerFromConfig(instance->barConfig.layer);
    if (static_cast<std::uint32_t>(layer) > static_cast<std::uint32_t>(highest)) {
      highest = layer;
    }
  }
  return highest;
}

bool Bar::isAttachedPanelBarSettled(wl_output* output, std::string_view barName) const noexcept {
  const BarInstance* instance = instanceForBar(output, barName);
  if (instance == nullptr || !barSupportsSlideBehavior(instance->barConfig)) {
    return true;
  }
  constexpr float kSettledThreshold = 0.999F;
  return instance->hideOpacity >= kSettledThreshold;
}

void Bar::revealAutoHideForAttachedPanel(wl_output* output, std::string_view barName) {
  BarInstance* instance = instanceForBar(output, barName);
  if (instance != nullptr) {
    revealAutoHideBar(*instance);
  }
}

void Bar::setAttachedPanelGeometry(
    wl_output* output, std::string_view barName, std::optional<AttachedPanelGeometry> geometry
) {
  BarInstance* instance = instanceForBar(output, barName);
  if (instance == nullptr) {
    return;
  }

  instance->attachedPanelGeometry = geometry;
  if (instance->surface != nullptr && instance->surface->width() > 0 && instance->surface->height() > 0) {
    applyBarShadowStyle(
        *instance, m_config->config().shell.shadow, static_cast<float>(instance->surface->width()),
        static_cast<float>(instance->surface->height())
    );
    instance->surface->requestRedraw();
  }
}

void Bar::beginAttachedPopup(wl_surface* surface) {
  auto* instance = instanceForSurface(surface);
  if (instance == nullptr) {
    return;
  }
  ++instance->attachedPopupCount;
}

void Bar::endAttachedPopup(wl_surface* surface) {
  auto* instance = instanceForSurface(surface);
  if (instance == nullptr) {
    return;
  }
  if (instance->attachedPopupCount > 0) {
    --instance->attachedPopupCount;
  }
  if (instance->attachedPopupCount > 0) {
    return;
  }
  instance->pointerInside =
      m_platform != nullptr && m_platform->hasPointerPosition() && m_platform->lastPointerSurface() == surface;
  if (instance->pointerInside) {
    instance->lastPointerSx = static_cast<float>(m_platform->lastPointerX());
    instance->lastPointerSy = static_cast<float>(m_platform->lastPointerY());
    instance->inputDispatcher.pointerEnter(
        instance->lastPointerSx, instance->lastPointerSy, m_platform->lastInputSerial()
    );
  } else {
    instance->inputDispatcher.pointerLeave();
  }
  if (instance->surface != nullptr) {
    instance->surface->requestRedraw();
  }
  if (!instance->pointerInside && m_hoveredInstance == instance) {
    m_hoveredInstance = nullptr;
  } else if (instance->pointerInside) {
    m_hoveredInstance = instance;
  }
  if (!barPointerHideAllowed(*instance) || instance->pointerInside) {
    return;
  }
  const bool suppressAutoHide =
      (m_autoHideSuppressionCallback != nullptr) ? m_autoHideSuppressionCallback(*instance) : false;
  if (!suppressAutoHide) {
    startHideFadeOut(*instance);
  }
}

void Bar::show() {
  for (const auto& instance : m_instances) {
    if (instance != nullptr) {
      instance->ipcLayoutReleased = false;
    }
  }
  applyIpcVisibility(true);
}

void Bar::hide() {
  for (const auto& instance : m_instances) {
    if (instance != nullptr && !barSupportsSlideBehavior(instance->barConfig)) {
      // bar-hide IPC always frees layout on non-autohide bars (v4 isVisible=false), regardless of reserve_space.
      instance->ipcLayoutReleased = true;
    }
  }
  applyIpcVisibility(false);
}

void Bar::suppressDisplay() {
  if (m_overlayDisplaySuppressed) {
    return;
  }
  m_overlayDisplaySuppressed = true;
  m_wasVisibleBeforeOverlaySuppress = isVisible();
  hide();
}

void Bar::unsuppressDisplay() {
  if (!m_overlayDisplaySuppressed) {
    return;
  }
  m_overlayDisplaySuppressed = false;
  if (m_wasVisibleBeforeOverlaySuppress) {
    show();
  }
}

void Bar::toggle() {
  const bool anyEffectivelyVisible = std::ranges::any_of(m_instances, [this](const auto& inst) {
    return inst != nullptr && instanceEffectivelyVisible(*inst);
  });

  if (anyEffectivelyVisible) {
    for (const auto& instance : m_instances) {
      if (instance != nullptr && !barSupportsSlideBehavior(instance->barConfig)) {
        instance->ipcLayoutReleased = true;
      }
    }
    applyIpcVisibility(false);
    return;
  }

  for (const auto& instance : m_instances) {
    if (instance != nullptr) {
      instance->ipcLayoutReleased = false;
    }
  }
  applyIpcVisibility(true);
}

void Bar::syncInstances() {
  const auto& outputs = m_platform->outputs();
  const auto& bars = m_config->config().bars;

  const auto geometryChanged = [](const BarInstance& instance, const WaylandOutput& output) {
    return instance.outputLogicalX != output.logicalX
        || instance.outputLogicalY != output.logicalY
        || instance.outputLogicalWidth != output.effectiveLogicalWidth()
        || instance.outputLogicalHeight != output.effectiveLogicalHeight();
  };

  std::erase_if(m_lastActiveWorkspaceByOutput, [&outputs](const auto& pair) {
    return std::ranges::find(outputs, pair.first, &WaylandOutput::name) == outputs.end();
  });

  for (const auto& output : outputs) {
    if (!output.done || !output.hasUsableGeometry()) {
      continue;
    }
    auto& last = m_lastActiveWorkspaceByOutput[output.name];
    if (last.empty()) {
      last = activeWorkspaceId(m_platform->workspaces(output.output));
    }
  }

  // Layer-shell surfaces are output-bound, but some compositors do not reposition an existing surface after that
  // output moves. Recreate every bar on an affected output to preserve their config-order stacking.
  std::unordered_set<std::uint32_t> outputsNeedingRecreate;
  for (const auto& instance : m_instances) {
    const auto output = std::ranges::find(outputs, instance->outputName, &WaylandOutput::name);
    if (output != outputs.end() && output->done && output->hasUsableGeometry() && geometryChanged(*instance, *output)) {
      outputsNeedingRecreate.insert(output->name);
    }
  }

  // Remove instances for outputs that no longer exist or whose output geometry changed.
  std::erase_if(m_instances, [&outputs, &outputsNeedingRecreate, this](const auto& inst) {
    const auto it = std::ranges::find(outputs, inst->outputName, &WaylandOutput::name);
    const bool found = it != outputs.end() && it->done && it->hasUsableGeometry();
    const bool recreate = found && outputsNeedingRecreate.contains(inst->outputName);
    if (!found || recreate) {
      kLog.info("removing instance for output {}", inst->outputName);
    }
    if (!found || recreate) {
      if (inst->surface != nullptr) {
        m_surfaceMap.erase(inst->surface->wlSurface());
      }
      if (m_hoveredInstance == inst.get()) {
        m_hoveredInstance = nullptr;
      }
    }
    return !found || recreate;
  });

  // Create instances for each bar definition × each output
  for (std::size_t barIdx = 0; barIdx < bars.size(); ++barIdx) {
    for (const auto& output : outputs) {
      if (!output.done || !output.hasUsableGeometry()) {
        continue;
      }

      bool exists = std::ranges::any_of(m_instances, [&output, barIdx](const auto& inst) {
        return inst->outputName == output.name && inst->barIndex == barIdx;
      });
      if (!exists) {
        auto resolved = ConfigService::resolveForOutput(bars[barIdx], output);
        if (!resolved.enabled) {
          continue;
        }
        createInstance(output, barIdx, resolved);
      }
    }
  }

  syncIdleInhibitorAnchors();
  reevaluateSmartAutoHide();
}

void Bar::createInstance(const WaylandOutput& output, std::size_t barIndex, const BarConfig& barConfig) {
  auto instance = std::make_unique<BarInstance>();
  instance->outputName = output.name;
  instance->output = output.output;
  instance->scale = output.scale;
  instance->outputLogicalX = output.logicalX;
  instance->outputLogicalY = output.logicalY;
  instance->outputLogicalWidth = output.effectiveLogicalWidth();
  instance->outputLogicalHeight = output.effectiveLogicalHeight();
  instance->barConfig = barConfig;
  instance->barIndex = barIndex;
  instance->isNotchMode = barConfig.dynamicNotch;

  const auto anchor = instance->isNotchMode ? LayerShellAnchor::Top : positionToAnchor(barConfig.position);
  BarSurfaceSpec surfaceSpec{};
  if (instance->isNotchMode) {
    // Notch surfaces anchor to Top alone so wlr-layer-shell never clamps
    // requestSize() width: no Left/Right anchors, zero margins, exclusiveZone = -1.
    surfaceSpec.surfaceWidth = static_cast<std::uint32_t>(kNotchCollapsedWidth);
    surfaceSpec.surfaceHeight = static_cast<std::uint32_t>(kNotchCollapsedHeight);
    surfaceSpec.exclusiveZone = -1;
  } else {
    surfaceSpec = computeBarSurfaceSpec(barConfig, m_config->config().shell.shadow);
  }

  kLog.info(
      "creating #{} \"{}\" on {} ({}), thickness={} position={} reserve_space={} exclusive_zone={}", barIndex,
      barConfig.name, output.connectorName, output.description, barConfig.thickness, barConfig.position,
      barConfig.reserveSpace, surfaceSpec.exclusiveZone
  );

  auto surfaceConfig = LayerSurfaceConfig{
      .nameSpace = "noctalia-bar-" + barConfig.name,
      .layer = layerShellLayerFromConfig(barConfig.layer),
      .anchor = anchor,
      .width = surfaceSpec.surfaceWidth,
      .height = surfaceSpec.surfaceHeight,
      .exclusiveZone = surfaceSpec.exclusiveZone,
      .marginTop = surfaceSpec.marginTop,
      .marginRight = surfaceSpec.marginRight,
      .marginBottom = surfaceSpec.marginBottom,
      .marginLeft = surfaceSpec.marginLeft,
      .defaultHeight = surfaceSpec.surfaceHeight,
      .prewarmBlur = barConfig.compositorBlur,
  };

  instance->surface = std::make_unique<LayerSurface>(m_platform->wayland(), std::move(surfaceConfig));
  instance->surface->setRenderContext(m_renderContext);

  auto* inst = instance.get();
  instance->surface->setConfigureCallback([this, inst](std::uint32_t width, std::uint32_t height) {
    buildScene(*inst, width, height);
  });
  instance->surface->setPrepareFrameCallback([this, inst](bool needsUpdate, bool needsLayout) {
    prepareFrame(*inst, needsUpdate, needsLayout);
  });
  instance->surface->setFrameTickCallback([inst](float deltaMs) {
    tickWidgets(inst->startWidgets, deltaMs);
    tickWidgets(inst->centerWidgets, deltaMs);
    tickWidgets(inst->endWidgets, deltaMs);
    const bool launcherOpen = PanelManager::instance().isOpenPanel("launcher");
    auto updateLauncherActive = [&launcherOpen](std::vector<std::unique_ptr<Widget>>& widgets) {
      for (auto& widget : widgets) {
        if (widget->configName() == "launcher") {
          if (auto* launcher = dynamic_cast<LauncherWidget*>(widget.get())) {
            launcher->setActive(launcherOpen);
          }
        }
      }
    };
    updateLauncherActive(inst->startWidgets);
    updateLauncherActive(inst->centerWidgets);
    updateLauncherActive(inst->endWidgets);
  });

  instance->surface->setAnimationManager(&instance->animations);
  populateWidgets(*instance);

  if (!instance->surface->initialize(output.output)) {
    kLog.warn("failed to initialize surface for output {}", output.name);
    return;
  }

  m_surfaceMap[instance->surface->wlSurface()] = instance.get();
  m_instances.push_back(std::move(instance));
}

void Bar::destroyInstance(std::uint32_t outputName) {
  std::erase_if(m_instances, [outputName, this](const auto& inst) {
    if (inst->surface != nullptr) {
      m_surfaceMap.erase(inst->surface->wlSurface());
    }
    if (m_hoveredInstance == inst.get()) {
      m_hoveredInstance = nullptr;
    }
    return inst->outputName == outputName;
  });
}

void Bar::populateWidgets(BarInstance& instance) {
  instance.deadZoneBindings.resolve(
      noctalia::bar::WidgetActionBindings::Inputs{
          .widgetDefaults = noctalia::bar::deadZoneGestureDefaults(),
          .widgetActions = &instance.barConfig.deadZone.actions,
          .widgetContext = "bar." + instance.barConfig.name + ".dead_zone",
          .widgetName = instance.barConfig.name,
          .widgetType = "dead zone",
      }
  );
  {
    std::string summary;
    for (const auto gesture : noctalia::bar::allGestures()) {
      const auto* action = instance.deadZoneBindings.find(gesture);
      if (action == nullptr) {
        continue;
      }
      if (!summary.empty()) {
        summary += ", ";
      }
      summary += std::format("{}={}", gestureConfigKey(gesture), action->commandLine());
    }
    // Runs once per bar per reload, mirroring the per-widget line: the first thing to check when a
    // dead zone binding does not fire.
    kLog.debug("bar.{}.dead_zone: {}", instance.barConfig.name, summary.empty() ? "no bindings" : summary);
  }

  const auto& widgetConfigs = m_config->config().widgets;
  const auto labelFontWeight = static_cast<FontWeight>(instance.barConfig.fontWeight);
  const std::string barFontFamily = (instance.barConfig.fontFamily && !instance.barConfig.fontFamily->empty())
      ? *instance.barConfig.fontFamily
      : m_config->config().shell.fontFamily;
  // Creates one widget for `name`. When `groupSpec` is set the widget is a member of a capsule group and
  // takes the group's capsule style + foreground; otherwise it resolves its own per-widget/bar capsule.
  auto createWidget = [&](const std::string& name, const WidgetBarCapsuleSpec* groupSpec,
                          const std::optional<ColorSpec>* groupForeground, std::vector<std::unique_ptr<Widget>>& dest) {
    const WidgetConfig* wcPtr = nullptr;
    if (auto it = widgetConfigs.find(name); it != widgetConfigs.end()) {
      wcPtr = &it->second;
    }
    const std::string_view widgetType =
        wcPtr != nullptr && !wcPtr->type.empty() ? std::string_view(wcPtr->type) : std::string_view(name);
    const CommonWidgetOptions options =
        resolveCommonWidgetOptions(instance.barConfig, wcPtr, widgetType, instance.barConfig.scale);
    if (!options.enabled) {
      return;
    }
    auto widget = m_widgetFactory->create(
        name, instance.output, options.contentScale, instance.barConfig.position, instance.barConfig.name,
        static_cast<float>(instance.barConfig.widgetSpacing), options.enableScroll
    );
    if (widget == nullptr) {
      return;
    }
    widget->setConfigName(name);
    widget->applyCommonOptions(options, labelFontWeight, barFontFamily, std::format("widget.{}", name));
    widget->setActionContext(
        IpcInvocationContext{
            .widgetName = name,
            .widgetType = wcPtr != nullptr ? wcPtr->type : name,
            .barName = instance.barConfig.name,
            .output = instance.output,
        }
    );
    widget->resolveGestureBindings(
        wcPtr != nullptr ? wcPtr->type : name, wcPtr, &instance.barConfig.actions,
        std::format("bar.{}", instance.barConfig.name), &m_actionDispatcher
    );
    widget->setBarCapsuleSpec(groupSpec != nullptr ? *groupSpec : options.capsule);
    if (options.color.has_value()) {
      widget->setWidgetForeground(options.color);
    } else if (groupForeground != nullptr && groupForeground->has_value()) {
      widget->setWidgetForeground(*groupForeground);
    } else if (instance.barConfig.widgetColor.has_value()) {
      widget->setWidgetForeground(instance.barConfig.widgetColor);
    }
    if (options.iconColor.has_value()) {
      widget->setWidgetIconColor(options.iconColor);
    } else if (groupForeground != nullptr && groupForeground->has_value()) {
      widget->setWidgetIconColor(*groupForeground);
    } else if (instance.barConfig.widgetIconColor.has_value()) {
      widget->setWidgetIconColor(instance.barConfig.widgetIconColor);
    }
    dest.push_back(std::move(widget));
  };

  // Expands a lane's entries: group tokens become contiguous member widgets sharing the group's capsule.
  auto createWidgets = [&](const std::vector<std::string>& names, std::vector<std::unique_ptr<Widget>>& dest) {
    for (const auto& name : names) {
      if (isCapsuleGroupToken(name)) {
        const BarCapsuleGroupStyle* group = findBarCapsuleGroupStyle(instance.barConfig, capsuleGroupTokenId(name));
        if (group == nullptr) {
          kLog.warn("bar.{}: lane entry \"{}\" has no matching capsule_group", instance.barConfig.name, name);
          continue;
        }
        if (!group->enabled) {
          continue;
        }
        const WidgetBarCapsuleSpec groupSpec = capsuleSpecFromGroup(instance.barConfig, *group);
        for (const auto& member : group->members) {
          createWidget(member, &groupSpec, &group->foreground, dest);
        }
        continue;
      }
      createWidget(name, nullptr, nullptr, dest);
    }
  };

  createWidgets(instance.barConfig.startWidgets, instance.startWidgets);
  createWidgets(instance.barConfig.centerWidgets, instance.centerWidgets);
  createWidgets(instance.barConfig.endWidgets, instance.endWidgets);

#ifndef NDEBUG
  // Prepend a red "debug" pill to the end section if running a debug build
  auto debugWidget = m_widgetFactory->create(
      "debug_indicator", instance.output, instance.barConfig.scale, instance.barConfig.position,
      instance.barConfig.name, static_cast<float>(instance.barConfig.widgetSpacing)
  );
  if (debugWidget != nullptr) {
    debugWidget->setConfigName("debug_indicator");
    debugWidget->setFontScale(instance.barConfig.fontScale);
    debugWidget->setLabelFontWeight(labelFontWeight);
    debugWidget->setLabelFontFamily(barFontFamily);
    debugWidget->create();
    instance.endWidgets.insert(instance.endWidgets.begin(), std::move(debugWidget));
  }
#endif
}

void Bar::attachWidgetsToSections(BarInstance& instance) {
  const bool isVertical = instance.barConfig.position == "left" || instance.barConfig.position == "right";
  const auto widgetSpacing = static_cast<float>(instance.barConfig.widgetSpacing);
  const bool hoverHighlight = instance.barConfig.hoverHighlight;

  instance.widgetByRoot.clear();
  instance.hoverHighlightWidget = nullptr;
  instance.peekWidget = nullptr;
  instance.widgetPeekDelayTimer.stop();
  if (instance.hoverUnderlay != nullptr) {
    while (!instance.hoverUnderlay->children().empty()) {
      instance.hoverUnderlay->removeChild(instance.hoverUnderlay->children().back().get());
    }
  }

  // Hover overlay: sits above the capsule fill (same zIndex, later sibling) and below the
  // content; fill/visibility are driven by the hover animation.
  auto addHoverBox = [hoverHighlight](Widget& widget, Node& shell) -> Box* {
    if (!hoverHighlight || !widget.wantsBarHoverHighlight()) {
      return nullptr;
    }
    Box* boxPtr = nullptr;
    shell.addChild(
        ui::box({
            .out = &boxPtr,
            .fill = scaleAlpha(widget.widgetForegroundOr(colorSpecFromRole(ColorRole::OnSurface)), 0.0F),
            .visible = false,
            .configure = [](Box& box) { box.setZIndex(-1); },
        })
    );
    widget.setBarHoverBox(boxPtr);
    return boxPtr;
  };

  auto attach = [&](std::vector<std::unique_ptr<Widget>>& widgets, std::vector<BarCapsuleRun>& capsuleRuns,
                    Flex* section) {
    if (section == nullptr) {
      return;
    }

    for (auto& widget : widgets) {
      widget->setAnimationManager(&instance.animations);
      widget->setUpdateCallback([surface = instance.surface.get()] {
        if (surface != nullptr) {
          surface->requestUpdate();
        }
      });
      widget->setRedrawCallback([surface = instance.surface.get()] {
        if (surface != nullptr) {
          surface->requestRedraw();
        }
      });
      widget->setFrameTickRequestCallback([surface = instance.surface.get()] {
        if (surface != nullptr) {
          surface->requestFrameTick();
        }
      });
      if (auto* plugin = dynamic_cast<PluginWidget*>(widget.get()); plugin != nullptr) {
        plugin->setUpdateDeferralCallback([] {
          auto* panel = PanelManager::current();
          return panel != nullptr && panel->isPanelTransitionActive();
        });
      }
      widget->setPanelToggleCallback([this, inst = &instance](
                                         std::string_view panelId, std::string_view context,
                                         std::optional<float> anchorSurfaceX, std::optional<float> anchorSurfaceY,
                                         Widget::PanelActivation activation
                                     ) {
        float anchorX = inst->lastPointerSx;
        float anchorY = inst->lastPointerSy;
        if (anchorSurfaceX.has_value()) {
          anchorX = *anchorSurfaceX;
        }
        if (anchorSurfaceY.has_value()) {
          anchorY = *anchorSurfaceY;
        }
        if (m_platform != nullptr && inst->output != nullptr) {
          if (const auto* out = m_platform->findOutputByWl(inst->output); out != nullptr && out->hasUsableGeometry()) {
            const auto [surfaceX, surfaceY] = surfaceOriginForOutputLocal(*inst, *out);
            anchorX += surfaceX;
            anchorY += surfaceY;
          }
        }
        PanelOpenRequest request{
            .output = inst->output,
            .anchorX = anchorX,
            .anchorY = anchorY,
            .hasExplicitAnchor = anchorSurfaceX.has_value() || anchorSurfaceY.has_value(),
            .hasAnchorPosition = true,
            .context = context,
            .sourceBarName = inst->barConfig.name
        };
        if (activation == Widget::PanelActivation::Open) {
          PanelManager::instance().openPanel(std::string(panelId), request);
        } else {
          PanelManager::instance().togglePanel(std::string(panelId), request);
        }
        if (PanelManager::instance().isOpenPanel(panelId)) {
          suppressTooltipForOpenPanel(panelId);
        }
      });
      if (auto* tray = dynamic_cast<TrayWidget*>(widget.get())) {
        tray->setHoverOverlayParent(instance.hoverUnderlay);
      }

      widget->create();
      if (widget->outerNode() != nullptr) {
        instance.widgetByRoot[widget->outerNode()] = widget.get();
      }
    }

    capsuleRuns.clear();

    auto addPlainWidget = [&](Widget& widget) {
      widget.setBarCapsuleScene(nullptr, nullptr);
      // No capsule: the hover pill lives on the bar-level underlay (unclipped, no layout
      // footprint) and is positioned after sections are laid out.
      if (hoverHighlight
          && instance.hoverUnderlay != nullptr
          && !widget.isBarClickThrough()
          && !widget.noGapAroundMe()) {
        addHoverBox(widget, *instance.hoverUnderlay);
      }
      auto* added = section->addChild(widget.releaseRoot());
      if (widget.noGapAroundMe()) {
        section->setChildGapExcluded(added, true);
      }
      if (widget.expandsInLane()) {
        added->setFlexGrow(1.0F);
      }
    };

    auto addSingleCapsule = [&](Widget& widget) {
      const auto& cap = widget.barCapsuleSpec();
      auto shell = ui::node({});
      Node* shellPtr = shell.get();
      shellPtr->setClipChildren(true);
      const float scale = widget.contentScale();
      Box* bgPtr = nullptr;
      auto capsuleBg = ui::box({
          .out = &bgPtr,
          .fill = scaleAlpha(cap.fill, cap.opacity),
          .configure = [&cap, scale](Box& bg) {
            if (cap.border.has_value()) {
              bg.setBorder(*cap.border, cap.borderWidth * scale);
            } else {
              bg.clearBorder();
            }
            bg.setZIndex(-1);
          },
      });
      shellPtr->addChild(std::move(capsuleBg));
      Box* hoverPtr = addHoverBox(widget, *shellPtr);
      shellPtr->addChild(widget.releaseRoot());
      widget.setBarCapsuleScene(shellPtr, bgPtr);
      if (auto* area = dynamic_cast<InputArea*>(widget.root())) {
        area->setTooltipAnchorNode(shellPtr);
      }
      capsuleRuns.push_back(
          BarCapsuleRun{
              .shell = shellPtr,
              .bg = bgPtr,
              .container = nullptr,
              .content = widget.outerNode(),
              .spec = cap,
              .contentScale = widget.contentScale(),
              .widgets = {&widget},
              .hoverBoxes = hoverPtr != nullptr ? std::vector<Box*>{hoverPtr} : std::vector<Box*>{},
          }
      );
      auto* added = section->addChild(std::move(shell));
      if (widget.noGapAroundMe()) {
        section->setChildGapExcluded(added, true);
      }
      // The shell, not the widget root, is the lane's flex child.
      if (widget.expandsInLane()) {
        added->setFlexGrow(1.0F);
      }
    };

    // Members of the same group share one resolved style by construction (see resolveWidgetBarCapsuleSpec),
    // so adjacency + matching group ID is sufficient to merge. Per-widget scale does not split the group:
    // the run is sized from its largest member's scale below so a differently scaled member still fits.
    auto canJoinCapsuleGroup = [](const Widget& first, const Widget& next) {
      const auto& firstSpec = first.barCapsuleSpec();
      const auto& nextSpec = next.barCapsuleSpec();
      return firstSpec.enabled
          && nextSpec.enabled
          && !first.isAnchor()
          && !next.isAnchor()
          && !firstSpec.group.empty()
          && firstSpec.group == nextSpec.group;
    };

    std::size_t index = 0;
    while (index < widgets.size()) {
      auto& widget = widgets[index];
      if (widget->root() == nullptr) {
        ++index;
        continue;
      }

      const auto& cap = widget->barCapsuleSpec();
      if (!cap.enabled) {
        addPlainWidget(*widget);
        ++index;
        continue;
      }

      if (widget->isAnchor() || cap.group.empty()) {
        addSingleCapsule(*widget);
        ++index;
        continue;
      }

      std::size_t runEnd = index + 1;
      while (runEnd < widgets.size()
             && widgets[runEnd] != nullptr
             && widgets[runEnd]->root() != nullptr
             && canJoinCapsuleGroup(*widget, *widgets[runEnd])) {
        ++runEnd;
      }

      if (runEnd - index < 2) {
        addSingleCapsule(*widget);
        ++index;
        continue;
      }

      auto shell = ui::node({});
      Node* shellPtr = shell.get();
      shellPtr->setClipChildren(true);
      const float scale = widget->contentScale();
      Box* bgPtr = nullptr;
      auto capsuleBg = ui::box({
          .out = &bgPtr,
          .fill = scaleAlpha(cap.fill, cap.opacity),
          .configure = [&cap, scale](Box& bg) {
            if (cap.border.has_value()) {
              bg.setBorder(*cap.border, cap.borderWidth * scale);
            } else {
              bg.clearBorder();
            }
            bg.setZIndex(-1);
          },
      });
      shellPtr->addChild(std::move(capsuleBg));

      // Visual order: with accordion + Start direction the always-visible first member sits last,
      // so the hidden members unfold before it along the lane's main axis. Flex children,
      // run.widgets and run.hoverBoxes must all follow this same order.
      const bool accordion = cap.accordion && (runEnd - index >= 2);
      const bool accordionStart = accordion && cap.accordionDirection == BarAccordionDirection::Start;
      std::vector<std::size_t> memberOrder;
      memberOrder.reserve(runEnd - index);
      if (accordionStart) {
        for (std::size_t memberIndex = index + 1; memberIndex < runEnd; ++memberIndex) {
          memberOrder.push_back(memberIndex);
        }
        memberOrder.push_back(index);
      } else {
        for (std::size_t memberIndex = index; memberIndex < runEnd; ++memberIndex) {
          memberOrder.push_back(memberIndex);
        }
      }

      std::vector<Box*> hoverBoxes;
      if (hoverHighlight) {
        hoverBoxes.reserve(memberOrder.size());
        for (const std::size_t memberIndex : memberOrder) {
          hoverBoxes.push_back(
              instance.hoverUnderlay != nullptr ? addHoverBox(*widgets[memberIndex], *instance.hoverUnderlay) : nullptr
          );
        }
      }

      auto inner = ui::flex(
          isVertical ? FlexDirection::Vertical : FlexDirection::Horizontal,
          {
              .align = FlexAlign::Center,
              .gap = cap.widgetSpacing.value_or(widgetSpacing),
          }
      );
      Flex* innerPtr = inner.get();
      // Accordion members are clipped to the reveal window, not the padded shell: the capsule
      // padding is wider than the member gap at larger padding values, which would otherwise leave
      // the next member's leading edge showing inside the collapsed pill.
      Node* clipPtr = nullptr;
      if (accordion) {
        auto clip = ui::node({});
        clipPtr = clip.get();
        clipPtr->setClipChildren(true);
        clipPtr->addChild(std::move(inner));
        shellPtr->addChild(std::move(clip));
      } else {
        shellPtr->addChild(std::move(inner));
      }

      BarCapsuleRun run;
      run.shell = shellPtr;
      run.bg = bgPtr;
      run.container = innerPtr;
      run.content = innerPtr;
      run.spec = cap;
      run.contentScale = widget->contentScale();
      run.hoverBoxes = std::move(hoverBoxes);
      run.accordion = accordion;
      run.accordionDurationMs = cap.accordionDurationMs.value_or(static_cast<float>(kBarRevealDurationMs));
      run.accordionDelayMs = cap.accordionDelayMs.value_or(static_cast<float>(kBarRevealDelayMs));
      run.accordionClip = clipPtr;
      run.accordionDirection = cap.accordionDirection;
      run.accordionVisibleIndex = accordionStart ? memberOrder.size() - 1 : 0;

      for (const std::size_t memberIndex : memberOrder) {
        auto& member = widgets[memberIndex];
        member->setBarCapsuleScene(shellPtr, bgPtr);
        run.widgets.push_back(member.get());
        auto* added = innerPtr->addChild(member->releaseRoot());
        if (auto* area = dynamic_cast<InputArea*>(member->root())) {
          area->setTooltipAnchorNode(shellPtr);
        }
        if (member->noGapAroundMe()) {
          innerPtr->setChildGapExcluded(added, true);
        }
      }

      capsuleRuns.push_back(std::move(run));
      section->addChild(std::move(shell));
      index = runEnd;
    }
  };

  attach(instance.startWidgets, instance.startCapsuleRuns, instance.startSection);
  attach(instance.centerWidgets, instance.centerCapsuleRuns, instance.centerSection);
  attach(instance.endWidgets, instance.endCapsuleRuns, instance.endSection);
}

void Bar::updateWidgetHoverHighlight(BarInstance& instance, InputArea* hoveredArea) {
  Widget* target = widgetFromHoveredArea(instance, hoveredArea);
  if (target != nullptr && (target->barHoverBox() == nullptr || !target->wantsBarHoverTint())) {
    target = nullptr;
  }
  if (target == instance.hoverHighlightWidget) {
    return;
  }
  if (instance.hoverHighlightWidget != nullptr) {
    animateWidgetHoverHighlight(instance, *instance.hoverHighlightWidget, false);
  }
  instance.hoverHighlightWidget = target;
  if (target != nullptr) {
    animateWidgetHoverHighlight(instance, *target, true);
  }
}

void Bar::animateWidgetHoverHighlight(BarInstance& instance, Widget& widget, bool hovered) {
  Box* box = widget.barHoverBox();
  if (box == nullptr) {
    return;
  }
  const ColorSpec fill = widget.widgetForegroundOr(colorSpecFromRole(ColorRole::OnSurface));
  instance.animations.cancelForOwner(box);
  instance.animations.animate(
      widget.barHoverProgress(), hovered ? 1.0F : 0.0F, Style::animFast, Easing::EaseOutCubic,
      [&widget, box, fill](float progress) {
        widget.setBarHoverProgress(progress);
        box->setVisible(progress > 0.001F);
        box->setFill(scaleAlpha(fill, kWidgetHoverFillAlpha * progress));
      },
      {}, box
  );
  if (instance.surface != nullptr) {
    instance.surface->requestRedraw();
  }
}

void Bar::beginAccordionAnimation(BarInstance& instance, BarCapsuleRun& run, bool expanded) {
  run.accordionExpanded = expanded;
  instance.animations.cancelForOwner(run.shell);
  instance.animations.animate(
      run.accordionProgress, expanded ? 1.0F : 0.0F, run.accordionDurationMs, Easing::EaseOutCubic,
      [&run, surface = instance.surface.get()](float progress) {
        run.accordionProgress = progress;
        if (surface != nullptr) {
          surface->requestLayout();
        }
      },
      {}, run.shell
  );
}

void Bar::updateAccordionExpansion(BarInstance& instance, InputArea* hoveredArea) {
  Widget* target = widgetFromHoveredArea(instance, hoveredArea);

  bool changed = false;
  auto updateRuns = [&](std::vector<BarCapsuleRun>& runs) {
    for (auto& run : runs) {
      if (!run.accordion || run.shell == nullptr) {
        run.accordionDelayTimer.stop();
        continue;
      }
      const bool want = accordionRunWantsExpansion(instance, run, target);
      if (want == run.accordionExpanded) {
        run.accordionDelayTimer.stop();
        continue;
      }
      if (!want) {
        // Collapse stays immediate; a pending expand is void once the pointer leaves.
        run.accordionDelayTimer.stop();
        beginAccordionAnimation(instance, run, false);
        changed = true;
        continue;
      }
      // Expand honors accordion_delay_ms: arm a one-shot and re-verify hover when it fires, so a
      // pointer that already moved on never unfolds the group.
      if (run.accordionDelayMs <= 0.0F) {
        beginAccordionAnimation(instance, run, true);
        changed = true;
        continue;
      }
      if (run.accordionDelayTimer.active()) {
        continue;
      }
      run.accordionDelayTimer.start(
          std::chrono::milliseconds(static_cast<int>(run.accordionDelayMs)), [this, &instance, &run] {
            const Widget* nowTarget = widgetFromHoveredArea(instance, instance.inputDispatcher.hoveredArea());
            if (run.accordionExpanded || !accordionRunWantsExpansion(instance, run, nowTarget)) {
              return;
            }
            beginAccordionAnimation(instance, run, true);
            if (instance.surface != nullptr) {
              instance.surface->requestLayout();
            }
          }
      );
    }
  };
  updateRuns(instance.startCapsuleRuns);
  updateRuns(instance.centerCapsuleRuns);
  updateRuns(instance.endCapsuleRuns);
  // animate() only queues; the first tick needs a frame requested here.
  if (changed && instance.surface != nullptr) {
    instance.surface->requestLayout();
  }
}

void Bar::beginWidgetPeekAnimation(BarInstance& instance, Widget& widget, bool expanded) {
  widget.setPeekExpanded(expanded);
  instance.animations.cancelForOwner(widget.peekAnimationOwner());
  instance.animations.animate(
      widget.peekProgress(), expanded ? 1.0F : 0.0F, static_cast<float>(kBarRevealDurationMs), Easing::EaseOutCubic,
      [&widget, surface = instance.surface.get()](float progress) {
        widget.setPeekProgress(progress);
        if (surface != nullptr) {
          surface->requestLayout();
        }
      },
      {}, widget.peekAnimationOwner()
  );
  // animate() only queues; the first tick needs a frame requested here.
  if (instance.surface != nullptr) {
    instance.surface->requestLayout();
  }
}

void Bar::updateWidgetPeek(BarInstance& instance, InputArea* hoveredArea) {
  Widget* target = widgetFromHoveredArea(instance, hoveredArea);
  if (target != nullptr && !target->peekEnabled()) {
    target = nullptr;
  }
  if (target == instance.peekWidget) {
    return;
  }
  instance.widgetPeekDelayTimer.stop();
  // Collapse stays immediate; a pending reveal is void once the pointer moves on.
  if (instance.peekWidget != nullptr && instance.peekWidget->peekExpanded()) {
    beginWidgetPeekAnimation(instance, *instance.peekWidget, false);
  }
  instance.peekWidget = target;
  if (target == nullptr) {
    return;
  }
  if (target->peekDelayMs() <= 0.0F) {
    beginWidgetPeekAnimation(instance, *target, true);
    return;
  }
  instance.widgetPeekDelayTimer.start(
      std::chrono::milliseconds(static_cast<int>(target->peekDelayMs())), [this, &instance] {
        Widget* now = widgetFromHoveredArea(instance, instance.inputDispatcher.hoveredArea());
        if (now == nullptr || now != instance.peekWidget || now->peekExpanded()) {
          return;
        }
        beginWidgetPeekAnimation(instance, *now, true);
      }
  );
}

void Bar::rebuildInstanceContents(BarInstance& instance, const BarConfig& newConfig) {
  noctalia::profiling::ScopedTimer t(kLog, std::format("bar: rebuild contents [{}]", newConfig.name));

  const bool restartHideDelay =
      instance.autoHideDelayTimer.active() && instance.barConfig.autoHideDelayMs != newConfig.autoHideDelayMs;
  if (restartHideDelay) {
    instance.autoHideDelayTimer.stop();
  }

  // Drop any pointer hover/capture state pointing into the widgets we're about
  // to destroy. Hover will be re-acquired on the next pointer motion.
  instance.inputDispatcher.pointerLeave();

  instance.barConfig = newConfig;

  // Detach old widget root nodes from their sections and destroy the widgets.
  // Widgets release their root into the section on creation, so the section
  // owns those nodes — clearing the section frees the scene tree.
  auto clearChildren = [](Node* node) {
    if (node == nullptr) {
      return;
    }
    while (!node->children().empty()) {
      node->removeChild(node->children().back().get());
    }
  };
  clearChildren(instance.startSection);
  clearChildren(instance.centerSection);
  clearChildren(instance.endSection);
  instance.startWidgets.clear();
  instance.centerWidgets.clear();
  instance.endWidgets.clear();
  instance.startCapsuleRuns.clear();
  instance.centerCapsuleRuns.clear();
  instance.endCapsuleRuns.clear();

  // Refresh section-level layout knobs that may have changed (gap; direction
  // doesn't change because position is part of the surface-fields gate).
  const auto widgetSpacing = static_cast<float>(instance.barConfig.widgetSpacing);
  if (instance.startSection != nullptr) {
    instance.startSection->setGap(widgetSpacing);
  }
  if (instance.centerSection != nullptr) {
    instance.centerSection->setGap(widgetSpacing);
  }
  if (instance.endSection != nullptr) {
    instance.endSection->setGap(widgetSpacing);
  }

  populateWidgets(instance);
  attachWidgetsToSections(instance);

  applyBackgroundPalette(instance);
  syncBarSurfaceChrome(instance);

  if (instance.surface != nullptr) {
    // Re-run buildScene at the current surface size so radii / styling pick
    // up changes. The first-frame branch is skipped because sceneRoot is
    // already in place.
    const auto w = instance.surface->width();
    const auto h = instance.surface->height();
    if (w > 0 && h > 0) {
      buildScene(instance, w, h);
    }
    instance.surface->requestLayout();
  }
  if (restartHideDelay
      && !instance.pointerInside
      && instance.attachedPopupCount == 0
      && barPointerHideAllowed(instance)) {
    startHideFadeOut(instance);
  }
}

void Bar::tickWidgets(std::vector<std::unique_ptr<Widget>>& widgets, float deltaMs) { ::tickWidgets(widgets, deltaMs); }

bool Bar::widgetsNeedFrameTick(const std::vector<std::unique_ptr<Widget>>& widgets) {
  return ::widgetsNeedFrameTick(widgets);
}

bool Bar::instanceNeedsFrameTick(const BarInstance& instance) {
  return widgetsNeedFrameTick(instance.startWidgets)
      || widgetsNeedFrameTick(instance.centerWidgets)
      || widgetsNeedFrameTick(instance.endWidgets);
}

bool Bar::widgetsWantSecondTicks(const std::vector<std::unique_ptr<Widget>>& widgets) {
  return ::widgetsWantSecondTicks(widgets);
}

bool Bar::instanceWantsSecondTicks(const BarInstance& instance) {
  return instance.isNotchMode
      || widgetsWantSecondTicks(instance.startWidgets)
      || widgetsWantSecondTicks(instance.centerWidgets)
      || widgetsWantSecondTicks(instance.endWidgets);
}

bool Bar::wantsSecondTicks() const {
  return std::ranges::any_of(m_instances, [](const auto& instance) {
    return instance != nullptr && instanceWantsSecondTicks(*instance);
  });
}

void Bar::applyBackgroundPalette(BarInstance& instance) {
  if (instance.bg == nullptr) {
    return;
  }
  auto style = instance.bg->style();
  style.fill = colorForRole(ColorRole::Surface, instance.barConfig.backgroundOpacity);
  style.border = resolveColorSpec(instance.barConfig.border);
  style.borderWidth = instance.barConfig.borderWidth;
  instance.bg->setStyle(style);
}

void Bar::syncBarAutoHideInputRegion(BarInstance& instance) const {
  if (instance.surface == nullptr) {
    return;
  }
  const int surfW = static_cast<int>(instance.surface->width());
  const int surfH = static_cast<int>(instance.surface->height());
  if (instance.isNotchMode) {
    // The whole notch surface is interactive: the collapsed pill covers the 210x34
    // surface, and once expanded the surface must keep receiving pointer events so
    // inner buttons can be clicked.
    instance.clickThroughInputRegion.reset();
    instance.surface->setInputRegion({InputRect{0, 0, surfW, surfH}});
    return;
  }
  if (!instanceAcceptsPointerInput(instance)) {
    instance.clickThroughInputRegion.reset();
    instance.surface->setInputRegion({});
    return;
  }
  if (barConfigUsesSlideSurface(instance.barConfig)) {
    const bool fullSurface = instance.pointerInside
        || instance.attachedPopupCount > 0
        || instance.hideOpacity > 0.5F
        || (instance.barConfig.smartAutoHide && instance.smartAutoHidePinnedVisible);
    instance.clickThroughInputRegion.reset();
    instance.surface->setInputRegion(barAutoHideSurfaceInputRegion(instance.barConfig, surfW, surfH, fullSurface));
    return;
  }
  const auto barRect = barContentInputRegion(instance.barConfig, m_config->config().shell.shadow, surfW, surfH);
  if (instance.barConfig.deadZone.clickThrough) {
    auto rects = barWidgetsInputRegion(instance, barRect);
    if (instance.clickThroughInputRegion != rects) {
      instance.surface->setInputRegion(rects);
      instance.clickThroughInputRegion = std::move(rects);
    }
    return;
  }
  instance.clickThroughInputRegion.reset();
  instance.surface->setInputRegion({barRect});
}

void Bar::revealAutoHideBar(BarInstance& instance) {
  if (instance.autoHideDisablePending) {
    return;
  }
  if (!barSupportsSlideBehavior(instance.barConfig) || instance.surface == nullptr || instance.slideRoot == nullptr) {
    return;
  }

  instance.autoHideDelayTimer.stop();
  instance.ipcLayoutReleased = false;
  instance.animations.cancelForOwner(instance.slideRoot);
  const float current = instance.hideOpacity;
  wl_output* output = instance.output;
  const std::string barName = instance.barConfig.name;
  const auto notifyAttachedPanel = [output, barName] {
    PanelManager::instance().onAttachedBarRevealSettled(output, barName);
  };

  constexpr float kSettledThreshold = 0.999F;
  if (current >= kSettledThreshold) {
    const int surfW = static_cast<int>(instance.surface->width());
    const int surfH = static_cast<int>(instance.surface->height());
    instance.clickThroughInputRegion.reset();
    instance.surface->setInputRegion(barAutoHideSurfaceInputRegion(instance.barConfig, surfW, surfH, true));
    syncBarSurfaceChrome(instance);
    instance.surface->requestRedraw();
    notifyAttachedPanel();
    return;
  }

  instance.animations.animate(
      current, 1.0F, Style::animNormal, Easing::EaseOutCubic,
      [inst = &instance, this](float v) {
        inst->hideOpacity = v;
        syncBarSlideLayerTransform(*inst);
        syncBarSurfaceChrome(*inst);
      },
      notifyAttachedPanel, instance.slideRoot
  );
  const int surfW = static_cast<int>(instance.surface->width());
  const int surfH = static_cast<int>(instance.surface->height());
  instance.clickThroughInputRegion.reset();
  instance.surface->setInputRegion(barAutoHideSurfaceInputRegion(instance.barConfig, surfW, surfH, true));
  syncBarSurfaceChrome(instance);
  instance.surface->requestRedraw();
}

void Bar::syncBarSlideLayerTransform(BarInstance& instance) const {
  if (instance.slideRoot == nullptr) {
    return;
  }
  if (instance.barConfig.autoHide
      || instance.barConfig.smartAutoHide
      || instance.ipcLayoutReleased
      || instance.hideOpacity < 0.999F) {
    const float t = 1.0F - instance.hideOpacity;
    instance.slideRoot->setPosition(instance.slideHiddenDx * t, instance.slideHiddenDy * t);
  } else {
    instance.slideRoot->setPosition(0.0F, 0.0F);
  }
}

void Bar::applyBarCompositorBlur(BarInstance& instance) const {
  if (instance.surface == nullptr) {
    return;
  }
  if (!instance.barConfig.compositorBlur || !barContentVisuallyShown(instance)) {
    instance.surface->clearBlurRegion();
    return;
  }

  if (instance.bg == nullptr) {
    return;
  }
  float absX = 0.0F;
  float absY = 0.0F;
  Node::absolutePosition(instance.bg, absX, absY);
  const int px = static_cast<int>(std::lround(absX));
  const int py = static_cast<int>(std::lround(absY));
  const int pw = static_cast<int>(std::lround(std::max(0.0F, instance.bg->width())));
  const int ph = static_cast<int>(std::lround(std::max(0.0F, instance.bg->height())));
  const auto concave = barConcaveShape(instance.barConfig);
  // The bg node is the visual rect; tessellateShape expects the body rect and
  // expands it outward by logicalInset itself. With all-convex corners and no
  // inset it takes its own fast path down to a plain rounded rect.
  const int insetL = static_cast<int>(std::lround(concave.logicalInset.left));
  const int insetT = static_cast<int>(std::lround(concave.logicalInset.top));
  const int insetR = static_cast<int>(std::lround(concave.logicalInset.right));
  const int insetB = static_cast<int>(std::lround(concave.logicalInset.bottom));
  auto blurStrips = Surface::tessellateShape(
      px + insetL, py + insetT, pw - insetL - insetR, ph - insetT - insetB, concave.corners, concave.logicalInset,
      concave.radii
  );
  instance.surface->setBlurRegion(blurStrips);
}

void Bar::startHideFadeOut(BarInstance& instance, bool immediate) {
  if (instance.autoHideDisablePending || instance.smartAutoHidePinnedVisible) {
    return;
  }
  if (!immediate
      && instance.barConfig.autoHide
      && !instance.barConfig.smartAutoHide
      && instance.barConfig.autoHideDelayMs > 0) {
    if (!instance.autoHideDelayTimer.active()) {
      instance.autoHideDelayTimer.start(
          std::chrono::milliseconds(instance.barConfig.autoHideDelayMs), [this, inst = &instance] {
            if (inst->pointerInside || inst->attachedPopupCount > 0 || !barPointerHideAllowed(*inst)) {
              return;
            }
            const bool suppressed =
                (m_autoHideSuppressionCallback != nullptr) ? m_autoHideSuppressionCallback(*inst) : false;
            if (!suppressed) {
              startHideFadeOut(*inst, true);
            }
          }
      );
    }
    return;
  }
  instance.autoHideDelayTimer.stop();
  const float current = instance.hideOpacity;
  instance.animations.animate(
      current, 0.0F, Style::animNormal, Easing::EaseInQuad,
      [this, inst = &instance](float v) {
        inst->hideOpacity = v;
        syncBarSlideLayerTransform(*inst);
        syncBarSurfaceChrome(*inst);
      },
      [inst = &instance, this] {
        if (inst->surface == nullptr) {
          return;
        }
        syncBarAutoHideInputRegion(*inst);
        syncBarSurfaceChrome(*inst);
        inst->surface->requestRedraw();
      },
      instance.slideRoot
  );
  syncBarSurfaceChrome(instance);
  if (instance.surface != nullptr) {
    instance.surface->requestRedraw();
  }
}

void Bar::buildScene(BarInstance& instance, std::uint32_t width, std::uint32_t height) {
  uiAssertNotRendering("Bar::buildScene");
  if (m_renderContext == nullptr || instance.surface == nullptr) {
    return;
  }

  if (instance.isNotchMode) {
    kLog.info("notch configure: logical={}x{}", width, height);
    buildNotchScene(instance, width, height);
    return;
  }

  Renderer& renderer = instance.surface->renderTarget().renderer();

  const auto w = static_cast<float>(width);
  const auto h = static_cast<float>(height);
  const auto padding = static_cast<float>(instance.barConfig.padding);
  const auto widgetSpacing = static_cast<float>(instance.barConfig.widgetSpacing);
  const auto& shadowConfig = m_config->config().shell.shadow;
  const auto shadowOffset = shadowDirectionOffset(shadowConfig.direction);
  const float shadowSize = surface_shadow::enabled(instance.barConfig.shadow, shadowConfig)
      ? static_cast<float>(surface_shadow::kBlurRadius)
      : 0.0F;
  const auto shadowOffsetX = static_cast<float>(shadowOffset.x);
  const auto shadowOffsetY = static_cast<float>(shadowOffset.y);
  const bool isBottom = instance.barConfig.position == "bottom";
  const bool isRight = instance.barConfig.position == "right";
  const bool isVertical = (instance.barConfig.position == "left" || instance.barConfig.position == "right");
  const auto concave = barConcaveShape(instance.barConfig);

  const float innerSurfaceExtension = barInnerSurfaceExtension(instance.barConfig, shadowConfig, w, h);
  const auto barVisual = computeBarVisualGeometry(instance.barConfig, shadowConfig, w, h, innerSurfaceExtension);
  const float barAreaX = barVisual.x;
  const float barAreaY = barVisual.y;
  const float barAreaW = barVisual.width;
  const float barAreaH = barVisual.height;

  if (instance.sceneRoot == nullptr) {
    instance.sceneRoot = ui::node({});
    instance.sceneRoot->setAnimationManager(&instance.animations);
    instance.sceneRoot->setSize(w, h);

    auto slide = ui::node({});
    slide->setParticipatesInLayout(false);
    instance.slideRoot = instance.sceneRoot->addChild(std::move(slide));

    // Bar background
    instance.bg = static_cast<Box*>(instance.slideRoot->addChild(ui::box()));

    // Shadow — bar shape copy rendered with large SDF softness to simulate a blurred drop shadow.
    if (shadowSize > 0.0F) {
      instance.shadow = static_cast<Box*>(instance.slideRoot->addChild(
          ui::box({
              .configure = [](Box& shadow) { shadow.setHitTestVisible(false); },
          })
      ));

      auto leftClip = ui::node({});
      leftClip->setClipChildren(true);
      leftClip->setZIndex(-1);
      instance.shadowLeftClip = instance.slideRoot->addChild(std::move(leftClip));
      instance.shadowLeft = static_cast<Box*>(instance.shadowLeftClip->addChild(ui::box()));

      auto rightClip = ui::node({});
      rightClip->setClipChildren(true);
      rightClip->setZIndex(-1);
      instance.shadowRightClip = instance.slideRoot->addChild(std::move(rightClip));
      instance.shadowRight = static_cast<Box*>(instance.shadowRightClip->addChild(ui::box()));
    }
    // Note: shadow is inserted before bar sections so it renders below them (z=-1 is set below).

    auto contentClip = ui::node({});
    contentClip->setClipChildren(true);
    instance.contentClip = instance.slideRoot->addChild(std::move(contentClip));

    auto hoverUnderlay = ui::node({});
    hoverUnderlay->setHitTestVisible(false);
    hoverUnderlay->setSize(static_cast<float>(w), static_cast<float>(h));
    instance.hoverUnderlay = instance.slideRoot->addChild(std::move(hoverUnderlay));

    auto makeSlot = [&instance] {
      auto slot = ui::node({});
      slot->setClipChildren(true);
      return instance.contentClip->addChild(std::move(slot));
    };
    instance.startSlot = makeSlot();
    instance.centerSlot = makeSlot();
    instance.endSlot = makeSlot();

    // Create section boxes
    auto makeSection = [widgetSpacing, isVertical] {
      auto section = ui::flex(
          isVertical ? FlexDirection::Vertical : FlexDirection::Horizontal,
          {
              .align = FlexAlign::Center,
              .gap = widgetSpacing,
          }
      );
      section->setMirrorInRtl(false);
      return section;
    };

    instance.startSection = static_cast<Flex*>(instance.startSlot->addChild(makeSection()));
    instance.centerSection = static_cast<Flex*>(instance.centerSlot->addChild(makeSection()));
    instance.endSection = static_cast<Flex*>(instance.endSlot->addChild(makeSection()));

    attachWidgetsToSections(instance);

    // Wire up InputDispatcher for this instance
    instance.inputDispatcher.setSceneRoot(instance.sceneRoot.get());
    instance.inputDispatcher.setCursorShapeCallback([this](std::uint32_t serial, std::uint32_t shape) {
      m_platform->setCursorShape(serial, shape);
    });
    instance.inputDispatcher.setHoverChangeCallback([this, inst = &instance](InputArea* /*old*/, InputArea* next) {
      if (next != nullptr) {
        next->setTooltipPlacement(tooltipPlacementAwayFromEdge(inst->barConfig.position));
      }
      TooltipManager::instance().onBarHoverChange(
          tooltipAreaForHover(*inst, next), inst->surface->layerSurface(), inst->output
      );
      updateWidgetHoverHighlight(*inst, next);
      updateWidgetPeek(*inst, next);
      updateAccordionExpansion(*inst, next);
    });

    if (instance.barConfig.smartAutoHide && m_platform != nullptr) {
      instance.smartAutoHidePinnedVisible = smartAutoHideWantsPinnedVisible(*m_platform, instance.output);
    }
    if (barConfigUsesSlideSurface(instance.barConfig)) {
      instance.slideRoot->setOpacity(1.0F);
      const bool startHidden =
          instance.barConfig.smartAutoHide ? !instance.smartAutoHidePinnedVisible : instance.barConfig.autoHide;
      instance.hideOpacity = startHidden ? 0.0F : 1.0F;
    } else {
      instance.slideRoot->setOpacity(1.0F);
      instance.hideOpacity = 1.0F;
    }

    instance.surface->setSceneRoot(instance.sceneRoot.get());
  }

  // Update root size on reconfigure
  instance.sceneRoot->setSize(w, h);
  if (instance.slideRoot != nullptr) {
    instance.slideRoot->setSize(w, h);
  }
  if (instance.hoverUnderlay != nullptr) {
    instance.hoverUnderlay->setSize(w, h);
  }

  // Background covers only the bar visual area (not the shadow extension).
  // Keep it exactly aligned with the shadow shape; the shadow shader now
  // draws only outside the rect, so any size mismatch is visible at corners.
  if (instance.bg != nullptr) {
    const RoundedRectStyle bgStyle{
        .fill = colorForRole(ColorRole::Surface, instance.barConfig.backgroundOpacity),
        .border = resolveColorSpec(instance.barConfig.border),
        .fillMode = FillMode::Solid,
        .corners = concave.corners,
        .logicalInset = concave.logicalInset,
        .radius = concave.radii,
        .softness = 0.0F,
        .borderWidth = instance.barConfig.borderWidth,
    };
    instance.bg->setStyle(bgStyle);
    // (barAreaX/Y/W/H) is the body; the shader expands outward by logicalInset into
    // the visual rect, so the node must be sized to the visual rect.
    instance.bg->setPosition(barAreaX - concave.logicalInset.left, barAreaY - concave.logicalInset.top);
    instance.bg->setSize(
        barAreaW + concave.logicalInset.left + concave.logicalInset.right,
        barAreaH + concave.logicalInset.top + concave.logicalInset.bottom
    );
  }

  instance.paletteConn = paletteChanged().connect([inst = &instance] {
    applyBackgroundPalette(*inst);
    if (inst->surface != nullptr) {
      inst->surface->requestRedraw();
    }
  });
  if (instance.contentClip != nullptr) {
    instance.contentClip->setPosition(barAreaX, barAreaY);
    instance.contentClip->setSize(barAreaW, barAreaH);
  }

  applyBarShadowStyle(instance, shadowConfig, w, h);

  layoutBarSections(instance, renderer, barAreaW, barAreaH, padding, isVertical);

  float contentLeft = barAreaX;
  float contentTop = barAreaY;
  float contentRight = barAreaX + barAreaW;
  float contentBottom = barAreaY + barAreaH;
  if (instance.shadow != nullptr) {
    const float sx = barAreaX + shadowOffsetX;
    const float sy = barAreaY + shadowOffsetY;
    contentLeft = std::min(contentLeft, sx);
    contentTop = std::min(contentTop, sy);
    contentRight = std::max(contentRight, sx + barAreaW);
    contentBottom = std::max(contentBottom, sy + barAreaH);
  }
  // Concave spikes extend past the body on the inner edge; include them so the bar
  // slides fully off-screen when hidden.
  contentLeft -= concave.logicalInset.left;
  contentTop -= concave.logicalInset.top;
  contentRight += concave.logicalInset.right;
  contentBottom += concave.logicalInset.bottom;
  const auto hiddenDelta = computeAutoHideHiddenDelta(
      isVertical, isBottom, isRight, w, h, contentLeft, contentTop, contentRight, contentBottom
  );
  instance.slideHiddenDx = hiddenDelta.first;
  instance.slideHiddenDy = hiddenDelta.second;
  syncBarSlideLayerTransform(instance);

  // A rebuilt scene may sit on a new surface, so always send the region once.
  instance.clickThroughInputRegion.reset();
  syncBarAutoHideInputRegion(instance);
  syncBarSurfaceChrome(instance);
}

// ---------------------------------------------------------------------------
// Dynamic notch (phase 1): minimal jet-black shell with spring-animated expand
// (210x34 <-> 1600x460). No tabs, cards, or complex widgets yet.
// ---------------------------------------------------------------------------

void Bar::buildNotchScene(BarInstance& instance, std::uint32_t width, std::uint32_t height) {
  uiAssertNotRendering("Bar::buildNotchScene");
  if (m_renderContext == nullptr || instance.surface == nullptr) {
    return;
  }
  Renderer& renderer = instance.surface->renderTarget().renderer();
  const float w = static_cast<float>(width);
  const float h = static_cast<float>(height);

  if (instance.sceneRoot == nullptr) {
    instance.sceneRoot = ui::node({});
    instance.sceneRoot->setAnimationManager(&instance.animations);
    instance.sceneRoot->setSize(w, h);

    // Synchronized BarConcaveShape silhouette: jet-black fill, hairline border,
    // 12px outward concave top ears, interpolated bottom corner radius.
    instance.notchBackground = static_cast<Box*>(instance.sceneRoot->addChild(ui::box({})));

    // Collapsed root: centered pill row (music glyph left, 5-dot visualizer right).
    auto collapsedRoot = ui::node({});
    instance.notchCollapsedRoot = collapsedRoot.get();
    instance.sceneRoot->addChild(std::move(collapsedRoot));
    auto musicGlyph = ui::glyph(
        {.glyph = "music", .glyphSize = 20.0F, .color = ColorSpec{.fixed = rgbHex(0xFFFFFF)}});
    instance.notchCollapsedRoot->addChild(std::move(musicGlyph));
    for (int i = 0; i < 5; ++i) {
      auto dot = ui::box({});
      dot->setStyle(RoundedRectStyle{.fill = rgbHex(0x8E8E93), .radius = Radii(2.0F), .softness = 0.0F});
      instance.notchCollapsedRoot->addChild(std::move(dot));
    }

    // Expanded root: the 6-tab jet-black dashboard (faded in by notchProgress).
    auto expandedRoot = ui::node({.clipChildren = true});
    instance.notchExpandedRoot = expandedRoot.get();
    instance.sceneRoot->addChild(std::move(expandedRoot));
    buildNotchDashboard(instance);

    // Input area covering the 210x34 collapsed pill: enter/click expands.
    auto pill = ui::inputArea(
        {
            .onEnter = [inst = &instance, this](const InputArea::PointerData&) {
              if (inst != nullptr && inst->surface != nullptr) {
                animateNotchExpand(*inst, true);
              }
            },
            .onClick = [inst = &instance, this](const InputArea::PointerData&) {
              if (inst != nullptr && inst->surface != nullptr) {
                animateNotchExpand(*inst, true);
              }
            },
        });
    instance.notchPillInput = static_cast<InputArea*>(instance.sceneRoot->addChild(std::move(pill)));

    instance.inputDispatcher.setSceneRoot(instance.sceneRoot.get());
    instance.inputDispatcher.setHoverChangeCallback([this, inst = &instance](InputArea* /*old*/,
                                                                             InputArea* next) {
      if (next != nullptr) {
        next->setTooltipPlacement(tooltipPlacementAwayFromEdge(inst->barConfig.position));
      }
      TooltipManager::instance().onBarHoverChange(tooltipAreaForHover(*inst, next),
                                                  inst->surface->layerSurface(), inst->output);
    });
  }

  instance.sceneRoot->setSize(w, h);
  instance.surface->setSceneRoot(instance.sceneRoot.get());
  recomputeNotchGeometry(instance);
  layoutNotchContent(instance, renderer);
}

void Bar::recomputeNotchGeometry(BarInstance& instance) {
  const float p = std::clamp(instance.notchProgress, 0.0F, 1.0F);
  instance.notchCurrentWidth =
      kNotchCollapsedWidth + p * (kNotchExpandedWidth - kNotchCollapsedWidth);
  instance.notchCurrentHeight =
      kNotchCollapsedHeight + p * (kNotchExpandedHeight - kNotchCollapsedHeight);
  const float w = instance.notchCurrentWidth;
  const float h = instance.notchCurrentHeight;

  const bool collapsed = p <= 0.05F;
  if (instance.notchCollapsedRoot != nullptr) {
    instance.notchCollapsedRoot->setVisible(collapsed);
  }
  if (instance.notchExpandedRoot != nullptr) {
    instance.notchExpandedRoot->setVisible(!collapsed);
    if (!collapsed) {
      instance.notchExpandedRoot->setOpacity(p);
    }
  }

  // Background silhouette resized to the exact interpolated currentSize every frame.
  if (instance.notchBackground != nullptr) {
    const float bottomRadius = kNotchBottomRadiusCollapsed
        + p * (kNotchBottomRadiusExpanded - kNotchBottomRadiusCollapsed);
    RoundedRectStyle style;
    style.fill = rgbHex(0x000000);
    style.border = rgbHex(0x2B2B2F);
    style.borderWidth = 1.0F;
    style.fillMode = FillMode::Solid;
    style.softness = 0.0F;
    style.corners = {CornerShape::Concave, CornerShape::Concave, CornerShape::Convex,
                     CornerShape::Convex};
    style.logicalInset = {0.0F, kNotchTopEarRadius, 0.0F, 0.0F};
    style.radius = Radii{kNotchTopEarRadius, kNotchTopEarRadius, bottomRadius, bottomRadius};
    instance.notchBackground->setStyle(style);
    instance.notchBackground->setPosition(0.0F, 0.0F);
    instance.notchBackground->setSize(w, h);
  }

  if (instance.notchCollapsedRoot != nullptr) {
    instance.notchCollapsedRoot->setPosition(0.0F, 0.0F);
    instance.notchCollapsedRoot->setSize(w, h);
  }
  if (instance.notchExpandedRoot != nullptr) {
    instance.notchExpandedRoot->setPosition(0.0F, 0.0F);
    instance.notchExpandedRoot->setSize(w, h);
  }
  if (instance.notchPillInput != nullptr) {
    // When expanded, the collapsed-pill input area would sit on top of the expanded
    // content (including the top-right action buttons) and swallow pointer events.
    // Hide it when expanded; it's only needed when collapsed to re-open the notch.
    instance.notchPillInput->setVisible(collapsed);
    if (collapsed) {
      instance.notchPillInput->setPosition(0.0F, 0.0F);
      instance.notchPillInput->setSize(kNotchCollapsedWidth, kNotchCollapsedHeight);
    }
  }
}

void Bar::layoutNotchContent(BarInstance& instance, Renderer& renderer) {
  if (!instance.isNotchMode || instance.surface == nullptr) {
    return;
  }
  recomputeNotchGeometry(instance);
  const float w = instance.notchCurrentWidth;
  const float h = instance.notchCurrentHeight;

  if (instance.notchProgress <= 0.05F && instance.notchCollapsedRoot != nullptr
      && !instance.notchCollapsedRoot->children().empty()) {
    const float pillX = 14.0F;
    if (auto* glyph = dynamic_cast<Glyph*>(instance.notchCollapsedRoot->children()[0].get())) {
      glyph->measure(renderer);
      glyph->setPosition(pillX, (h - glyph->height()) * 0.5F);
    }
    const float dotSize = 4.0F;
    const float dotGap = 8.0F;
    const float dotsW = 5.0F * dotSize + 4.0F * dotGap;
    const float dotsX = std::max(pillX + 60.0F, w - 14.0F - dotsW);
    for (std::size_t i = 1; i < instance.notchCollapsedRoot->children().size() && i <= 5; ++i) {
      auto* dot = dynamic_cast<Box*>(instance.notchCollapsedRoot->children()[i].get());
      if (dot == nullptr) {
        continue;
      }
      dot->setPosition(dotsX + static_cast<float>(i - 1) * (dotSize + dotGap),
                       (h - dotSize) * 0.5F);
      dot->setSize(dotSize, dotSize);
    }
  }

  if (instance.notchProgress > 0.05F && instance.notchExpandedRoot != nullptr) {
    layoutNotchDashboard(instance, renderer, w, h);
  }
}

void Bar::setNotchActiveTab(BarInstance& instance, std::size_t tab) {
  if (tab >= kNotchTabCount) {
    return;
  }
  instance.notchActiveTab = tab;
  auto& d = instance.notchDashboard;
  // Top-row nav tabs: pill/glyph/label only exist for indices 0..kNotchNavTabCount-1.
  for (std::size_t i = 0; i < kNotchNavTabCount; ++i) {
    const bool active = (i == tab);
    if (d.tabPills[i] != nullptr) {
      d.tabPills[i]->setVisible(active);
    }
    if (d.tabGlyphs[i] != nullptr) {
      d.tabGlyphs[i]->setColor(ColorSpec{.fixed = active ? kNotchText : kNotchTextMuted});
    }
    if (d.tabLabels[i] != nullptr) {
      d.tabLabels[i]->setVisible(true);
      d.tabLabels[i]->setColor(ColorSpec{.fixed = active ? kNotchText : kNotchTextMuted});
    }
  }
  // All tab containers (0..12): show only the active one.
  for (std::size_t i = 0; i < kNotchTabCount; ++i) {
    if (d.tabs[i] != nullptr) {
      d.tabs[i]->setVisible(i == tab);
    }
  }
  // Focus the search input when the search tab becomes active.
  if (tab == 7 && d.searchInput != nullptr && d.searchInput->inputArea() != nullptr) {
    instance.inputDispatcher.setFocus(d.searchInput->inputArea());
  }
}

namespace {

InputArea::PointerCallback notchVoidClick(std::function<void()> cb) {
  return [cb = std::move(cb)](const InputArea::PointerData&) {
    if (cb) {
      cb();
    }
  };
}

// Colored, clickable icon built from a Glyph (exact color control) over an InputArea.
Glyph* notchIcon(Node* parent, float x, float y, float size, const std::string& glyphName, Color color,
                 std::function<void()> onClick = nullptr) {
  auto g = ui::glyph({.glyph = glyphName, .glyphSize = size, .color = ColorSpec{.fixed = color}});
  auto* glyph = g.get();
  glyph->setPosition(x, y);
  parent->addChild(std::move(g));
  if (onClick != nullptr) {
    auto cb = std::move(onClick);
    auto area = ui::inputArea({.x = x, .y = y, .width = size, .height = size,
                               .onClick = notchVoidClick(std::move(cb))});
    parent->addChild(std::move(area));
  }
  return glyph;
}

// Recursively measure every Label/Glyph in a subtree so they have non-zero
// bounds (they are positioned absolutely by build time, but never sized until
// measured). Plain nodes/boxes/sliders carry explicit sizes and are skipped.
static void measureTextAndGlyphs(Node* node, Renderer& renderer) {
  if (auto* label = dynamic_cast<Label*>(node)) {
    label->measure(renderer);
  }
  if (auto* glyph = dynamic_cast<Glyph*>(node)) {
    glyph->measure(renderer);
  }
  for (auto& child : node->children()) {
    measureTextAndGlyphs(child.get(), renderer);
  }
}

std::string formatFileSize(const std::filesystem::path& p) {
  std::error_code ec;
  const auto fsize = std::filesystem::file_size(p, ec);
  if (ec) {
    return "0 B";
  }
  const double mb = static_cast<double>(fsize) / (1024.0 * 1024.0);
  if (mb >= 1.0) {
    return std::format("{:.1f} MB", mb);
  }
  const double kb = static_cast<double>(fsize) / 1024.0;
  if (kb >= 1.0) {
    return std::format("{:.1f} KB", kb);
  }
  return std::format("{} B", fsize);
}

std::string shellQuote(const std::string& s) {
  std::string out = "'";
  for (char c : s) {
    if (c == '\'') {
      out += "'\\''";
    } else {
      out += c;
    }
  }
  out += "'";
  return out;
}

// ---------------------------------------------------------------------------
// Notes VirtualGridView tile (row) and adapter for smooth scrolling.
// Mirrors the ClipboardListRow / ClipboardListAdapter pattern from clipboard_panel.cpp.
// ---------------------------------------------------------------------------
constexpr float kNotesRowHeight = 36.0F; // Compact row height (single line inside pill)
constexpr float kNotesDateGap = 2.0F; // tiny padding between note content and its date
constexpr float kNotesCardWidth = 952.0F;
constexpr float kNotesCardHeight = 36.0F;
constexpr float kNotesIconSize = 12.0F; // Lead note glyph size (smaller)
constexpr float kNotesTitleFontSize = 13.0F; // Note title font size (slightly smaller than input bar)
constexpr float kNotesMetaFontSize = 10.0F; // Timestamp meta font size (inline, muted, smaller)
constexpr std::size_t kNotesOverscanRows = 3;

class NoteRow final : public InputArea {
public:
  std::function<void()> onCopy;
  std::function<void()> onTrash;
  std::function<void()> onToggle;
  std::function<void()> onExpand;

  NoteRow(float scale) : m_scale(scale) {
    setVisible(false);

    // Card background: slim compact row, 10px radius.
    addChild(
        ui::box({
            .out = &m_card,
            .fill = ColorSpec{.fixed = kNotchCard},
            .border = ColorSpec{.fixed = kNotchHairline},
            .borderWidth = 1.0F,
            .radius = 9.0F * scale,
        })
    );

    // Note text: single line, left aligned with padding, vertically centered.
    // Match the reminder text style used in the same notch dashboard.
    m_title = static_cast<Label*>(addChild(ui::label({
        .out = &m_title,
        .text = "",
        .fontSize = kNotesTitleFontSize,
        .fontWeight = FontWeight::Medium,
        .color = ColorSpec{.fixed = kNotchText},
        .maxWidth = 600.0F,
        .maxLines = 1,
        .ellipsize = TextEllipsize::End,
        .configure = [](Label& label) { label.setHitTestVisible(false); },
    })));

    // Timestamp meta shown inline with the title inside the pill.
    m_metaLabel = static_cast<Label*>(addChild(ui::label({
        .out = &m_metaLabel,
        .text = "",
        .fontSize = kNotesMetaFontSize,
        .fontWeight = FontWeight::Normal,
        .color = ColorSpec{.fixed = kNotchTextMuted},
        .maxWidth = 600.0F,
        .maxLines = 1,
        .ellipsize = TextEllipsize::End,
        .configure = [](Label& label) { label.setHitTestVisible(false); },
    })));

    // Lead note glyph (left of the text column), mirroring the clipboard row lead.
    m_leadGlyph = static_cast<Glyph*>(addChild(ui::glyph({
        .out = &m_leadGlyph,
        .glyph = "file-text",
        .glyphSize = kNotesIconSize,
        .color = ColorSpec{.fixed = kNotchTextMuted},
        .configure = [](Glyph& glyph) { glyph.setHitTestVisible(false); },
    })));

    // "Expand >" link: shown only when text is truncated (ellipsis active).
    m_expandLink = static_cast<Label*>(addChild(ui::label({
        .out = &m_expandLink,
        .text = "Expand >",
        .fontSize = 9.0F,
        .fontWeight = FontWeight::Normal,
        .color = ColorSpec{.fixed = kNotchAccent},
        .visible = false,
        .configure = [](Label& label) { label.setHitTestVisible(false); },
    })));

    // Copy button (right side) — follows clipboard panel's compact icon button pattern.
    m_copyBtn = static_cast<Button*>(addChild(ui::button({
        .out = &m_copyBtn,
        .glyph = "copy",
        .glyphSize = 12.0F,
        .variant = ButtonVariant::Ghost,
        .minWidth = Style::controlHeightSm,
        .minHeight = Style::controlHeightSm,
        .padding = Style::spaceXs,
        .radius = Style::scaledRadiusMd(m_scale),
        .onClick = [this]() { if (onCopy) onCopy(); },
    })));

    // Trash button (right side) — destructive action, matching the clipboard panel.
    m_trashBtn = static_cast<Button*>(addChild(ui::button({
        .out = &m_trashBtn,
        .glyph = "trash",
        .glyphSize = 12.0F,
        .variant = ButtonVariant::Ghost,
        .minWidth = Style::controlHeightSm,
        .minHeight = Style::controlHeightSm,
        .padding = Style::spaceXs,
        .radius = Style::scaledRadiusMd(m_scale),
        .onClick = [this]() { if (onTrash) onTrash(); },
    })));

    // Toggle track pill (right side).
    addChild(
        ui::box({
            .out = &m_toggleTrack,
            .fill = ColorSpec{.fixed = kNotchHairline},
            .border = ColorSpec{.fixed = kNotchHairline},
            .borderWidth = 1.0F,
            .radius = 7.0F,
            .width = 26.0F,
            .height = 14.0F,
        })
    );

    // Toggle thumb circle.
    addChild(
        ui::box({
            .out = &m_toggleThumb,
            .fill = ColorSpec{.fixed = kNotchText},
            .radius = 5.0F,
            .width = 10.0F,
            .height = 10.0F,
        })
    );

    // Toggle input area (clickable hit area for pin toggle).
    m_toggleArea = static_cast<InputArea*>(addChild(ui::inputArea({
        .width = 34.0F,
        .height = 20.0F,
        .participatesInLayout = false,
        .onClick = [this](const InputArea::PointerData&) { if (onToggle) onToggle(); },
    })));

    // Expand link click area (bottom of row).
    m_expandArea = static_cast<InputArea*>(addChild(ui::inputArea({
        .participatesInLayout = false,
        .onClick = [this](const InputArea::PointerData&) { if (onExpand) onExpand(); },
    })));

    // Text click area: toggles expanded/collapsed preview.
    m_textArea = static_cast<InputArea*>(addChild(ui::inputArea({
        .participatesInLayout = false,
        .onClick = [this](const InputArea::PointerData&) { setExpanded(!m_expanded); },
    })));
  }

  void setOnCopy(std::function<void()> cb) { onCopy = std::move(cb); }
  void setOnTrash(std::function<void()> cb) { onTrash = std::move(cb); }
  void setOnToggle(std::function<void()> cb) { onToggle = std::move(cb); }
  void setOnExpand(std::function<void()> cb) { onExpand = std::move(cb); }

  void setSelected(bool selected) { m_selected = selected; }
  void setHovered(bool hovered) { m_hovered = hovered; }
  bool isSelected() const noexcept { return m_selected; }
  bool isHovered() const noexcept { return m_hovered; }

  void setExpanded(bool expanded) {
    if (m_expanded == expanded) return;
    m_expanded = expanded;
    if (m_title != nullptr) {
      m_title->setMaxLines(expanded ? 0 : 1);
    }
  }

  bool isExpanded() const noexcept { return m_expanded; }

  void setTruncated(bool truncated) {
    if (m_expandLink != nullptr) {
      m_expandLink->setVisible(truncated);
      m_expandLink->setParticipatesInLayout(truncated);
    }
  }

  void bind(
      Renderer& renderer,
      const std::string& text,
      const std::string& timestamp,
      bool pinned,
      float width,
      float height,
      std::size_t entryIndex,
      bool truncated
  ) {
    m_entryIndex = entryIndex;
    m_pinned = pinned;
    setVisible(true);
    setEnabled(true);
    setSize(width, height);

    // Update card background/border for selected/hovered/pinned state (mirrors clipboard row).
    const bool active = m_selected || m_hovered;
    if (m_card != nullptr) {
      m_card->setFill(active ? ColorSpec{.fixed = kNotchPill} : ColorSpec{.fixed = kNotchCard});
      m_card->setBorder(pinned ? kNotchAccent : kNotchHairline, pinned ? 2.0F : 1.0F);
    }

    // Lead note glyph (left of the text column).
    if (m_leadGlyph != nullptr) {
      m_leadGlyph->setVisible(true);
      m_leadGlyph->setParticipatesInLayout(true);
      m_leadGlyph->setColor(
          ColorSpec{.fixed = pinned ? kNotchAccent : (active ? kNotchText : kNotchTextMuted)});
    }

    // Update text content.
    if (m_title != nullptr) {
      m_title->setText(text);
      // Reset to collapsed state on rebind.
      m_expanded = false;
      m_title->setMaxLines(1);
      m_title->setEllipsize(TextEllipsize::End);
      m_title->setColor(ColorSpec{.fixed = kNotchText});
    }

    // Timestamp meta shown inline with the title inside the pill.
    if (m_metaLabel != nullptr) {
      m_metaLabel->setText(timestamp);
      m_metaLabel->setVisible(true);
      m_metaLabel->setParticipatesInLayout(true);
      m_metaLabel->setColor(ColorSpec{.fixed = kNotchTextMuted});
    }

    // Show/hide expand link based on truncation.
    setTruncated(truncated);

    // Themed button glyph colors: active -> primary text, inactive -> muted.
    if (m_copyBtn != nullptr && m_copyBtn->glyph() != nullptr) {
      m_copyBtn->glyph()->setColor(ColorSpec{.fixed = active ? kNotchText : kNotchTextMuted});
    }
    if (m_trashBtn != nullptr && m_trashBtn->glyph() != nullptr) {
      m_trashBtn->glyph()->setColor(ColorSpec{.fixed = active ? kNotchText : kNotchTextMuted});
    }
    // Toggle thumb accent when pinned.
    if (m_toggleThumb != nullptr) {
      m_toggleThumb->setFill(ColorSpec{.fixed = pinned ? kNotchAccent : kNotchText});
    }

    // Toggle track for pinned state.
    if (m_toggleTrack != nullptr) {
      m_toggleTrack->setFill(pinned ? ColorSpec{.fixed = rgbHex(0x5B9BFF)} : ColorSpec{.fixed = kNotchHairline});
    }

    // Layout internal elements.
    layout(renderer);
  }

private:
  void doLayout(Renderer& renderer) override {
    const float rowW = width();
    const float rowH = height();
    if (m_card != nullptr) {
      m_card->setPosition(0.0F, 0.0F);
      m_card->setSize(rowW, rowH);
    }

    const bool showExpand = m_expandLink != nullptr && m_expandLink->visible();
    const bool expanded = m_expanded;

    // Lead note glyph on the left edge, vertically centered.
    const float iconPx = kNotesIconSize; // fixed 12px
    const float leadX = 14.0F;
    if (m_leadGlyph != nullptr) {
      m_leadGlyph->setSize(iconPx, iconPx);
      m_leadGlyph->setPosition(leadX, (rowH - iconPx) * 0.5F);
    }

    // Action buttons on the right edge, laid out right-to-left: trash, copy, toggle.
    // 24x24px buttons with 4px top/bottom margin inside the 30px pill.
    const float btnPx = 24.0F;
    const float btnGap = 8.0F;
    const float rightEdge = rowW - Style::spaceSm * m_scale;
    const float trashX = rightEdge - btnPx;
    const float copyX = trashX - btnGap - btnPx;
    const float toggleRight = copyX - btnGap;
    const float toggleLeft = toggleRight - 26.0F;
    const float textZoneRight = toggleLeft - Style::spaceSm * m_scale;

    const float centerY = rowH * 0.5F;
    if (m_trashBtn != nullptr) {
      m_trashBtn->setSize(btnPx, btnPx);
      m_trashBtn->setPosition(trashX, centerY - btnPx * 0.5F);
      m_trashBtn->updateInputArea();
      m_trashHit = {trashX, centerY - btnPx * 0.5F, btnPx, btnPx};
    }
    if (m_copyBtn != nullptr) {
      m_copyBtn->setSize(btnPx, btnPx);
      m_copyBtn->setPosition(copyX, centerY - btnPx * 0.5F);
      m_copyBtn->updateInputArea();
      m_copyHit = {copyX, centerY - btnPx * 0.5F, btnPx, btnPx};
    }

    const float toggleY = centerY - 7.0F;
    const float thumbY = centerY - 5.0F;
    if (m_toggleTrack != nullptr) {
      m_toggleTrack->setSize(26.0F, 14.0F);
      m_toggleTrack->setPosition(toggleLeft, toggleY);
    }
    if (m_toggleThumb != nullptr) {
      m_toggleThumb->setSize(10.0F, 10.0F);
      m_toggleThumb->setPosition(m_pinned ? toggleLeft + 16.0F : toggleLeft + 2.0F, thumbY);
    }
    if (m_toggleArea != nullptr) {
      m_toggleArea->setPosition(toggleLeft, toggleY);
      m_toggleArea->setSize(26.0F, 14.0F);
      m_toggleHit = {toggleLeft, toggleY, 26.0F, 14.0F};
    }

    // Text column: note on top, date on bottom, stacked vertically inside the pill.
    const float textX0 = leadX + iconPx + 8.0F;
    const float maxTextW = std::max(0.0F, textZoneRight - textX0 - 14.0F);

    // Note title: top half of pill.
    float textH = 0.0F;
    if (m_title != nullptr) {
      m_title->setMaxWidth(maxTextW);
      m_title->setMaxLines(1);
      m_title->setEllipsize(TextEllipsize::End);
      m_title->measure(renderer);
      textH = m_title->height();
      const float titleY = Style::spaceXs - 0.5F;
      m_title->setPosition(textX0, titleY);
    }

    // Date meta: bottom-anchored inside the pill with a tiny gap above it so it never
    // touches the note content.
    if (m_metaLabel != nullptr) {
      m_metaLabel->setMaxWidth(maxTextW);
      m_metaLabel->measure(renderer);
      const float metaH = m_metaLabel->height();
      const float metaY = rowH - metaH - Style::spaceXs + kNotesDateGap;
      m_metaLabel->setPosition(textX0, metaY);
    }

    // Expand link below the title when text is truncated and not expanded.
    float expandX = 0.0F, expandY = 0.0F, expandW = 0.0F, expandH = 0.0F;
    if (showExpand) {
      m_expandLink->setMaxWidth(maxTextW);
      m_expandLink->measure(renderer);
      expandW = m_expandLink->width();
      expandH = m_expandLink->height();
      expandX = textX0;
      expandY = Style::spaceXs + textH + 3.0F;
      m_expandLink->setPosition(expandX, expandY);
      m_expandLink->setSize(expandW, expandH);
    }

    // Expand link click area matches the expand link rect.
    if (m_expandArea != nullptr && showExpand) {
      m_expandArea->setPosition(expandX, expandY);
      m_expandArea->setSize(expandW, expandH);
    } else if (m_expandArea != nullptr) {
      m_expandArea->setPosition(0.0F, 0.0F);
      m_expandArea->setSize(0.0F, 0.0F);
    }

    // Text click area covers the text region only (stops before buttons).
    if (m_textArea != nullptr) {
      m_textArea->setPosition(textX0, 0.0F);
      m_textArea->setSize(std::max(50.0F, maxTextW), rowH);
      m_textArea->setHitTestVisible(true);
    }

    InputArea::doLayout(renderer);
  }

  float m_scale = 1.0F;
  std::size_t m_entryIndex = static_cast<std::size_t>(-1);
  bool m_pinned = false;
  bool m_expanded = false;
  bool m_selected = false;
  bool m_hovered = false;
  Box* m_card = nullptr;
  Label* m_title = nullptr;
  Label* m_metaLabel = nullptr;
  Label* m_expandLink = nullptr;
  Glyph* m_leadGlyph = nullptr;
  InputArea* m_expandArea = nullptr;
  Button* m_copyBtn = nullptr;
  Button* m_trashBtn = nullptr;
  Box* m_toggleTrack = nullptr;
  Box* m_toggleThumb = nullptr;
  InputArea* m_toggleArea = nullptr;
  InputArea* m_textArea = nullptr;

public:
  // Cell-local button hit rects (set during doLayout) so the adapter can route
  // pointer presses to the correct button despite VirtualGridView's input area
  // intercepting cell-level presses.
  struct ButtonHit {
    float x = 0.0F, y = 0.0F, w = 0.0F, h = 0.0F;
  };
  ButtonHit m_copyHit{};
  ButtonHit m_trashHit{};
  ButtonHit m_toggleHit{};

  // Returns which button (if any) contains the given cell-local point.
  int buttonAt(float localX, float localY) const noexcept {
    if (m_copyBtn != nullptr && m_copyBtn->visible() &&
        localX >= m_copyHit.x && localX < m_copyHit.x + m_copyHit.w &&
        localY >= m_copyHit.y && localY < m_copyHit.y + m_copyHit.h) {
      return 0; // copy
    }
    if (m_trashBtn != nullptr && m_trashBtn->visible() &&
        localX >= m_trashHit.x && localX < m_trashHit.x + m_trashHit.w &&
        localY >= m_trashHit.y && localY < m_trashHit.y + m_trashHit.h) {
      return 1; // trash
    }
    if (m_toggleArea != nullptr && m_toggleArea->visible() &&
        localX >= m_toggleHit.x && localX < m_toggleHit.x + m_toggleHit.w &&
        localY >= m_toggleHit.y && localY < m_toggleHit.y + m_toggleHit.h) {
      return 2; // toggle
    }
    return -1;
  }
};

class NotesListAdapter final : public VirtualGridAdapter {
public:
  NotesListAdapter(
      float scale,
      const std::vector<std::pair<std::string, std::string>>* entries,
      const std::vector<bool>* pinned,
      std::function<void(std::size_t)> onCopy,
      std::function<void(std::size_t)> onTrash,
      std::function<void(std::size_t)> onToggle,
      std::function<void(std::size_t)> onExpand,
      const std::set<std::size_t>* expanded
  )
      : m_scale(scale),
        m_entries(entries),
        m_pinned(pinned),
        m_expanded(expanded),
        m_onCopy(std::move(onCopy)),
        m_onTrash(std::move(onTrash)),
        m_onToggle(std::move(onToggle)),
        m_onExpand(std::move(onExpand)) {}

  void setRenderer(Renderer* renderer) { m_renderer = renderer; }

  std::size_t itemCount() const override { return m_entries ? m_entries->size() : 0; }

  [[nodiscard]] std::unique_ptr<Node> createTile() override {
    return std::make_unique<NoteRow>(m_scale);
  }

  void bindTile(Node& tile, std::size_t index, bool selected, bool hovered) override {
    if (m_renderer == nullptr || m_entries == nullptr || m_pinned == nullptr || index >= m_entries->size()) {
      return;
    }
    auto* row = static_cast<NoteRow*>(&tile);
    const auto& [text, timestamp] = (*m_entries)[index];
    const bool pinned = index < m_pinned->size() && (*m_pinned)[index];

    // Track selection/hover state so the row can style itself (mirrors clipboard row).
    row->setSelected(selected);
    row->setHovered(hovered);

    // Determine if text is truncated (would exceed available width) and not already expanded.
    bool truncated = false;
    bool alreadyExpanded = m_expanded != nullptr && m_expanded->contains(index);
    if (!alreadyExpanded && m_renderer != nullptr) {
      m_titleTmp.setText(text);
      m_titleTmp.setFontSize(kNotesTitleFontSize);
      m_titleTmp.setFontWeight(FontWeight::Medium);
      m_titleTmp.measure(*m_renderer);
      const float textW = m_titleTmp.width();
      // Reserve room for the lead glyph, the right-hand action buttons/toggle, and padding.
      const float availW = kNotesCardWidth - 220.0F;
      truncated = textW > availW;
    }

    row->bind(*m_renderer, text, timestamp, pinned, kNotesCardWidth, kNotesRowHeight, index, truncated);

    // Wire up callbacks capturing this row's entry index.
    row->setOnCopy([this, index]() { if (m_onCopy) m_onCopy(index); });
    row->setOnTrash([this, index]() { if (m_onTrash) m_onTrash(index); });
    row->setOnToggle([this, index]() { if (m_onToggle) m_onToggle(index); });
    row->setOnExpand([this, index]() { if (m_onExpand) m_onExpand(index); });

    // Track the tile so onPointerPress can route cell-local presses to buttons.
    m_rowByIndex[index] = row;
  }

  // VirtualGridView's internal input area intercepts all cell-level pointer
  // presses (via tooltip areas). Route button-zone presses directly to the
  // note row's buttons so copy/trash/toggle work.
  bool onPointerPress(std::size_t index, float cellLocalX, float cellLocalY, float /*cellWidth*/,
                      float /*cellHeight*/) override {
    auto it = m_rowByIndex.find(index);
    if (it == m_rowByIndex.end()) {
      return false;
    }
    auto* row = static_cast<NoteRow*>(it->second);
    int btn = row->buttonAt(cellLocalX, cellLocalY);
    if (btn == 0) {
      if (m_onCopy) m_onCopy(index);
      return true;
    }
    if (btn == 1) {
      if (m_onTrash) m_onTrash(index);
      return true;
    }
    if (btn == 2) {
      if (m_onToggle) m_onToggle(index);
      return true;
    }
    return false;
  }

  void setTileVisible(Node& tile, bool visible) override {
    tile.setVisible(visible);
  }

  void releaseTile(Node& /*tile*/, Renderer& /*renderer*/) override {
    // No per-tile resources to release.
  }

private:
  float m_scale = 1.0F;
  const std::vector<std::pair<std::string, std::string>>* m_entries = nullptr;
  const std::vector<bool>* m_pinned = nullptr;
  const std::set<std::size_t>* m_expanded = nullptr;
  Renderer* m_renderer = nullptr;
  Label m_titleTmp; // Temporary label for measuring text width to detect truncation.
  // Maps logical index -> NoteRow tile so onPointerPress can route cell presses
  // to the correct row's buttons (VirtualGridView's input area intercepts them).
  std::map<std::size_t, Node*> m_rowByIndex;
  std::function<void(std::size_t)> m_onCopy;
  std::function<void(std::size_t)> m_onTrash;
  std::function<void(std::size_t)> m_onToggle;
  std::function<void(std::size_t)> m_onExpand;
};

} // namespace

void Bar::buildNotchDashboard(BarInstance& instance) {
  auto& d = instance.notchDashboard;
  Node* root = instance.notchExpandedRoot;

  // ---------- Header row (y=14, h=54) ----------
  auto* header = root->addChild(ui::node({}));
  d.headerRoot = header;

  static constexpr const char* kTabGlyphs[kNotchNavTabCount] = {"home", "music", "clipboard", "bell", "folder", "file-text"};
  static constexpr const char* kTabLabels[kNotchNavTabCount] = {"Home", "Music", "Clipboard", "Alerts", "Shelf", "Notes"};
  for (std::size_t i = 0; i < kNotchNavTabCount; ++i) {
    const float tabX = kNotchTabX0 + static_cast<float>(i) * kNotchTabStep;
    auto tab = ui::node({});
    auto pill = ui::box({.fill = ColorSpec{.fixed = kNotchPill}, .radius = kNotchTabPillRadius,
                         .width = kNotchTabPill, .height = kNotchTabPill});
    pill->setPosition(tabX, kNotchHeaderY);
    pill->setVisible(false);
    d.tabPills[i] = static_cast<Box*>(tab->addChild(std::move(pill)));
    auto hoverPill = ui::box({.fill = ColorSpec{.fixed = kNotchPill}, .radius = kNotchTabPillRadius,
                              .width = kNotchTabPill, .height = kNotchTabPill});
    hoverPill->setPosition(tabX, kNotchHeaderY);
    hoverPill->setVisible(false);
    d.tabHoverPills[i] = static_cast<Box*>(tab->addChild(std::move(hoverPill)));
    auto glyph = ui::glyph({.glyph = kTabGlyphs[i], .glyphSize = kNotchTabGlyphSize,
                            .color = ColorSpec{.fixed = kNotchTextMuted}});
    d.tabGlyphs[i] = static_cast<Glyph*>(tab->addChild(std::move(glyph)));
    const bool tabActive = i == 0;
    auto label = ui::label({.text = kTabLabels[i], .fontSize = kNotchTabLabelSize,
                            .fontWeight = FontWeight::Medium,
                            .color = ColorSpec{.fixed = tabActive ? kNotchText : kNotchTextMuted},
                            .textAlign = TextAlign::Center, .visible = true});
    d.tabLabels[i] = static_cast<Label*>(tab->addChild(std::move(label)));
    auto tabClick = [this, inst = &instance, i] {
      if (inst != nullptr) {
        inst->notchDashboard.notchActiveUtility = (std::size_t)-1; // clear utility highlight
        setNotchActiveTab(*inst, i);
      }
    };
    auto area = ui::inputArea({.x = tabX, .y = kNotchHeaderY, .width = kNotchTabPill, .height = kNotchTabPill,
                               .onEnter = [this, inst = &instance, i](const InputArea::PointerData&) {
                                 if (inst != nullptr) {
                                   animateNotchHoverPill(*inst, inst->notchDashboard.tabHoverPills[i], true);
                                 }
                               },
                               .onLeave = [this, inst = &instance, i]() {
                                 if (inst != nullptr) {
                                   animateNotchHoverPill(*inst, inst->notchDashboard.tabHoverPills[i], false);
                                 }
                               },
                               .onClick = notchVoidClick(std::move(tabClick))});
    tab->addChild(std::move(area));
    header->addChild(std::move(tab));
  }

  // Header right: date & clock (x=1212), battery, 5-action capsule (radius 20).
  d.headerClock = static_cast<Label*>(
      header->addChild(std::move(ui::label({.text = "Sat 28 Nov   11:21 AM", .fontSize = 14.0F,
                                            .fontWeight = FontWeight::Medium, .color = ColorSpec{.fixed = kNotchText}}))));
  d.headerBatteryGlyph = notchIcon(header, 0.0F, 0.0F, 20.0F, "battery-4", kNotchBatteryGreen, nullptr);
  d.headerBatteryPct = static_cast<Label*>(
      header->addChild(std::move(ui::label({.text = "78%", .fontSize = 14.0F, .fontWeight = FontWeight::Medium,
                                            .color = ColorSpec{.fixed = kNotchText}}))));

  // 5-action capsule: #141416 pill, radius 20.
  const float capX = 1360.0F;
  const float capY = 21.0F;
  const float capW = 212.0F;
  const float capH = 40.0F;
  auto capsule = ui::box({.fill = ColorSpec{.fixed = kNotchCard}, .radius = 20.0F,
                          .width = capW, .height = capH});
  capsule->setPosition(capX, capY);
  d.headerActionCapsule = static_cast<Box*>(header->addChild(std::move(capsule)));
  static constexpr const char* kActionGlyphs[5] = {"bolt", "color-picker", "pin", "external-link", "settings"};
  const float btnSize = 28.0F;
  const float btnY = capY + (capH - btnSize) * 0.5F;
  float btnX = capX + 16.0F;
  for (std::size_t i = 0; i < 5; ++i) {
      auto onClick = [this, inst = &instance, i] {
      if (inst == nullptr) {
        return;
      }
      auto& dash = inst->notchDashboard;
      switch (i) {
        case 0: { // Caffeine / keep-awake toggle
          if (m_idleInhibitor != nullptr) {
            bool enable = !m_idleInhibitor->enabled();
            m_idleInhibitor->setEnabled(enable);
            dash.notchCaffeineActive = enable;
            kLog.info("notch action: caffeine {}", enable ? "on" : "off");
          }
          break;
        }
        case 1: { // Edit layout mode toggle
          dash.notchEditMode = !dash.notchEditMode;
          kLog.info("notch action: edit-layout {}", dash.notchEditMode);
          break;
        }
        case 2: { // Pin / lock notch open
          inst->notchPinned = !inst->notchPinned;
          kLog.info("notch action: pin {}", inst->notchPinned);
          break;
        }
        case 3: { // Pop-out / open Control Center
          PanelManager::instance().togglePanel("control-center");
          kLog.info("notch action: pop-out control-center");
          break;
        }
        case 4: { // Open Settings
          PanelManager::instance().openSettingsWindow();
          kLog.info("notch action: settings");
          break;
        }
      }
    };
    d.headerActionButtons[i] = notchHoverIcon(instance, header, btnX, btnY, btnSize, kActionGlyphs[i], kNotchText,
                                              onClick, &d.headerActionActivePills[i], &d.headerActionAreas[i]);
    btnX += btnSize + 10.0F;
  }

  // ---------- Quick-utility sub-row (y=74, h=38) ----------
  auto* util = root->addChild(ui::node({}));
  d.utilRoot = util;
  // Bottom hairline border.
  auto border = ui::box({.fill = ColorSpec{.fixed = kNotchHairline}, .width = kNotchContentW,
                         .height = 1.0F});
  border->setPosition(kNotchContentX, kNotchUtilY + kNotchUtilH);
  util->addChild(std::move(border));
  static constexpr const char* kUtilGlyphs[7] = {"calendar", "search", "volume", "bluetooth", "activity", "typography", "adjustments"};
  const float utilBtnX0 = 20.0F;
  const float utilBtnStep = 42.0F;
  const float utilBtnY = 66.0F;
  const float utilBtnW = 36.0F;
  const float utilBtnH = 30.0F;
  const float utilGlyphSize = 16.0F;
  for (std::size_t i = 0; i < 7; ++i) {
    const float bx = utilBtnX0 + static_cast<float>(i) * utilBtnStep;
    // Pill background (#222225, radius 10), shown on hover/active.
    auto pill = ui::box({.fill = ColorSpec{.fixed = kNotchPill}, .radius = 9.0F,
                         .width = utilBtnW, .height = utilBtnH});
    pill->setPosition(bx, utilBtnY);
    pill->setVisible(i == d.notchActiveUtility);
    d.utilPills[i] = static_cast<Box*>(util->addChild(std::move(pill)));
    // Glyph centered in pill.
    const float gx = bx + (utilBtnW - utilGlyphSize) * 0.5F;
    const float gy = utilBtnY + (utilBtnH - utilGlyphSize) * 0.5F;
    d.utilGlyphs[i] = notchIcon(util, gx, gy, utilGlyphSize, kUtilGlyphs[i], kNotchTextMuted, nullptr);
    // Input area over the pill with animated hover feedback.
    auto area = ui::inputArea({.x = bx, .y = utilBtnY, .width = utilBtnW, .height = utilBtnH,
                               .onEnter = [this, inst = &instance, pill = d.utilPills[i], i](const InputArea::PointerData&) {
                                 if (pill != nullptr && inst != nullptr
                                     && inst->notchDashboard.notchActiveUtility != i) {
                                   animateNotchHoverPill(*inst, pill, true);
                                 }
                               },
                               .onLeave = [this, inst = &instance, pill = d.utilPills[i], i]() {
                                 if (pill != nullptr && inst != nullptr
                                     && inst->notchDashboard.notchActiveUtility != i) {
                                   animateNotchHoverPill(*inst, pill, false);
                                 }
                               },
                                .onClick = [this, inst = &instance, i](const InputArea::PointerData&) {
                                  if (inst != nullptr) {
                                    // Switch to utility tab 6+i and clear top-row nav selection.
                                    inst->notchDashboard.notchActiveUtility = i;
                                    setNotchActiveTab(*inst, 6 + i);
                                  }
                                }});
    util->addChild(std::move(area));
  }

  // ---------- 13 tab content containers (x=18, y=104, w=984, h=204) ----------
  for (std::size_t i = 0; i < kNotchTabCount; ++i) {
    auto container = ui::node({.x = kNotchContentX, .y = kNotchContentY, .width = kNotchContentW,
                               .height = kNotchContentH, .clipChildren = true});
    container->setVisible(i == 0);
    d.tabs[i] = static_cast<Node*>(root->addChild(std::move(container)));
  }

  // ---- Tab 0: Home ----
  buildNotchTabHome(instance);

  // ---- Tab 1: Music ----
  buildNotchTabMusic(instance);

  // ---- Tabs 2-5: lightweight shells ----
  buildNotchTabClipboard(instance);
  buildNotchTabAlerts(instance);
  buildNotchTabShelf(instance);
  buildNotchTabNotes(instance);

  // ---- Tabs 6-12: utility row tabs ----
  buildNotchTabCalendar(instance);
  buildNotchTabSearch(instance);
  buildNotchTabSound(instance);
  buildNotchTabBluetooth(instance);
  buildNotchTabSystem(instance);
  buildNotchTabSnippets(instance);
  buildNotchTabTools(instance);
}

void Bar::layoutNotchDashboard(BarInstance& instance, Renderer& renderer, float w, float h) {
  auto& d = instance.notchDashboard;
  Node* root = instance.notchExpandedRoot;
  root->setSize(w, h);

  // Sync tab visibility to the active tab.
  setNotchActiveTab(instance, instance.notchActiveTab);

  // Nav tabs: pill (52x52), 20px glyph centered, 13px label centered below.
  for (std::size_t i = 0; i < kNotchNavTabCount; ++i) {
    const float tabX = kNotchTabX0 + static_cast<float>(i) * kNotchTabStep;
    if (d.tabPills[i] != nullptr) {
      d.tabPills[i]->setPosition(tabX, kNotchHeaderY);
      d.tabPills[i]->setSize(kNotchTabPill, kNotchTabPill - 1.0F);
    }
    if (d.tabHoverPills[i] != nullptr) {
      d.tabHoverPills[i]->setPosition(tabX, kNotchHeaderY);
      d.tabHoverPills[i]->setSize(kNotchTabPill, kNotchTabPill - 1.0F);
    }
    if (d.tabGlyphs[i] != nullptr) {
      d.tabGlyphs[i]->setGlyphSize(kNotchTabGlyphSize);
      d.tabGlyphs[i]->measure(renderer);
      d.tabGlyphs[i]->setPosition(tabX + (kNotchTabPill - d.tabGlyphs[i]->width()) * 0.5F,
                                  kNotchHeaderY + 6.0F);
    }
    if (d.tabLabels[i] != nullptr) {
      d.tabLabels[i]->measure(renderer);
      d.tabLabels[i]->setPosition(tabX + (kNotchTabPill - d.tabLabels[i]->width()) * 0.5F,
                                  kNotchHeaderY + 32.0F);
    }
  }

  // Header right: date/time (145px) | gap12 | battery% (44px) + battery-4 glyph (green) | gap12 |
  // capsule (190x38), laid out to end flush at the right edge (x=1020), kept 18px inside.
  const float capW = 190.0F;
  const float capH = 38.0F;
  const float capX = kNotchDashW - 18.0F - capW;     // 812, capsule right edge at 1002 (1020-18)
  const float capY = kNotchHeaderY + (kNotchHeaderH - capH) * 0.5F;  // 22
  const float clockX = capX - 12.0F - 20.0F - 44.0F - 12.0F - 145.0F;  // 739
  const float batteryPctX = clockX + 145.0F + 12.0F;   // 896
  const float batteryGlyphX = batteryPctX + 44.0F;     // 940

  if (d.headerClock != nullptr) {
    d.headerClock->measure(renderer);
    d.headerClock->setPosition(clockX, 17.0F);
  }
  if (d.headerBatteryPct != nullptr) {
    d.headerBatteryPct->measure(renderer);
    d.headerBatteryPct->setPosition(batteryPctX, 17.0F);
  }
  if (d.headerBatteryGlyph != nullptr) {
    d.headerBatteryGlyph->setGlyphSize(20.0F);
    d.headerBatteryGlyph->measure(renderer);
    d.headerBatteryGlyph->setPosition(batteryGlyphX, 17.0F);
  }
  if (d.headerActionCapsule != nullptr) {
    d.headerActionCapsule->setPosition(capX, capY);
    d.headerActionCapsule->setSize(capW, capH);
  }
  // 5 action buttons inside the capsule: size 22, gap 12, padded 14px from the
  // capsule's left edge so all five fit within the 190px capsule.
  const float btnSize = 22.0F;
  const float btnGap = 12.0F;
  float btnX = capX + 14.0F;
  const float btnY = capY + (capH - btnSize) * 0.5F;
  const float btnPad = 6.0F;
  const float btnPillSize = btnSize + btnPad * 2.0F;
  for (std::size_t i = 0; i < 5; ++i) {
    if (d.headerActionButtons[i] != nullptr) {
      d.headerActionButtons[i]->setGlyphSize(btnSize);
      d.headerActionButtons[i]->measure(renderer);
      d.headerActionButtons[i]->setPosition(btnX, btnY);
    }
    if (d.headerActionActivePills[i] != nullptr) {
      d.headerActionActivePills[i]->setPosition(btnX - btnPad, btnY - btnPad);
      d.headerActionActivePills[i]->setSize(btnPillSize, btnPillSize);
      d.headerActionActivePills[i]->layout(renderer);
    }
    if (d.headerActionAreas[i] != nullptr) {
      d.headerActionAreas[i]->setPosition(btnX, btnY);
      d.headerActionAreas[i]->setSize(btnSize, btnSize);
    }
    btnX += btnSize + btnGap;
  }

  // Quick-utility row: position every utility button at x = 20 + i * 42, y = 66.
  const float utilBtnX0 = 20.0F;
  const float utilBtnStep = 42.0F;
  const float utilBtnY = 66.0F;
  const float utilBtnW = 36.0F;
  const float utilBtnH = 30.0F;
  const float utilGlyphSize = 16.0F;
  for (std::size_t i = 0; i < 7; ++i) {
    const float bx = utilBtnX0 + static_cast<float>(i) * utilBtnStep;
    if (d.utilPills[i] != nullptr) {
      d.utilPills[i]->setPosition(bx, utilBtnY);
      d.utilPills[i]->setSize(utilBtnW, utilBtnH);
      d.utilPills[i]->setVisible(i == d.notchActiveUtility);
    }
    if (d.utilGlyphs[i] != nullptr) {
      d.utilGlyphs[i]->setGlyphSize(utilGlyphSize);
      d.utilGlyphs[i]->measure(renderer);
      d.utilGlyphs[i]->setPosition(bx + (utilBtnW - utilGlyphSize) * 0.5F,
                                   utilBtnY + (utilBtnH - utilGlyphSize) * 0.5F);
    }
  }

  // Column 3 & 4 icon positions are now owned by their Flex columns (set at build time).

  // Measure all labels/glyphs in the header, utility row and the active tab so
  // they have non-zero bounds. (Positions were fixed at build time.)
  if (d.headerRoot != nullptr) {
    measureTextAndGlyphs(d.headerRoot, renderer);
  }
  if (d.utilRoot != nullptr) {
    measureTextAndGlyphs(d.utilRoot, renderer);
  }
  const std::size_t active = instance.notchActiveTab;
  if (active < kNotchTabCount && d.tabs[active] != nullptr) {
    measureTextAndGlyphs(d.tabs[active], renderer);
  }

  // Tab content containers sit at (18, 104, 984, 204); the Home tab's Flex row computes
  // child positions so all 4 cards spread out side-by-side instead of stacking at (0, 0).
  for (std::size_t i = 0; i < kNotchTabCount; ++i) {
    if (d.tabs[i] != nullptr) {
      d.tabs[i]->setPosition(kNotchContentX, kNotchContentY);
      d.tabs[i]->setSize(kNotchContentW, kNotchContentH);
    }
  }
  // Notes tab: lay out the quick-note input so its InputArea has non-zero hit bounds,
  // and auto-focus it when the Notes tab is active so typing works immediately.
  // Also lay out the notes list container and VirtualGridView so notes render correctly.
  if (d.notesQuickInput != nullptr && instance.notchActiveTab == 5) {
    d.notesQuickInput->setSize(924.0F, d.notesQuickInput->height());
    d.notesQuickInput->layout(renderer);
    if (d.notesListContainer != nullptr) {
    d.notesListContainer->setPosition(16.0F, 44.0F);
    d.notesListContainer->setSize(952.0F, 120.0F);
    d.notesListContainer->layout(renderer);
    }
    if (d.notesGrid != nullptr) {
      d.notesGrid->layout(renderer);
    }
    // Ensure the layer surface commits with keyboard interactivity OnDemand so Niri
    // routes wl_keyboard events to this surface (setKeyboardInteractivity commits internally).
    instance.surface->setKeyboardInteractivity(LayerShellKeyboard::OnDemand);
    instance.inputDispatcher.setFocus(d.notesQuickInput->inputArea());
  }
  if (d.notchHomeRow != nullptr) {
    d.notchHomeRow->layout(renderer);
  }
  // Ensure Music tab sliders render at full width immediately on tab switch,
  // not their default narrow width until first interaction.
  if (d.musicSeek != nullptr) {
    d.musicSeek->setSize(460.0F, d.musicSeek->height());
    d.musicSeek->layout(renderer);
  }
  if (d.musicVolume != nullptr) {
    d.musicVolume->setSize(396.0F, d.musicVolume->height());
    d.musicVolume->layout(renderer);
  }
  // Ensure Sound tab master slider renders at full width immediately on tab switch.
  if (instance.notchActiveTab == 8) {
    if (d.soundMasterVolume != nullptr) {
      d.soundMasterVolume->setSize(456.0F, d.soundMasterVolume->height());
      d.soundMasterVolume->layout(renderer);
    }
    // Lay out per-app stream rows and mute buttons so hit-boxes are non-zero.
    for (auto* row : d.soundStreamRows) {
      row->layout(renderer);
    }

    // Hard-align every Sound top-strip element to the same horizontal row (center y = 22)
    // after any layout() pass that might override build-time setPosition values.
    if (d.soundMasterMuteBtn != nullptr) {
      d.soundMasterMuteBtn->setPosition(318.0F, 6.0F);
      d.soundMasterMuteBtn->layout(renderer);
    }
    if (d.soundMicMuteBtn != nullptr) {
      d.soundMicMuteBtn->setPosition(876.0F, 6.0F);
      d.soundMicMuteBtn->layout(renderer);
    }
    if (d.soundSettingsBtn != nullptr) {
      d.soundSettingsBtn->setPosition(916.0F, 6.0F);
      d.soundSettingsBtn->layout(renderer);
    }
    if (d.soundMasterVolume != nullptr) {
      d.soundMasterVolume->setPosition(358.0F, 12.0F);
    }
    if (d.soundMasterPct != nullptr) {
      d.soundMasterPct->setPosition(822.0F, 14.0F);
    }
    if (d.soundSinkName != nullptr) {
      d.soundSinkName->setPosition(24.0F, (36.0F - d.soundSinkName->height()) * 0.5F);
    }
    if (d.soundSinkChevronGlyph != nullptr) {
      d.soundSinkChevronGlyph->setPosition(286.0F, 11.0F);
    }
  }
  // Bluetooth tab: lay out click hit-boxes so Power toggle and settings gear
  // have non-zero hit bounds and are clickable.
  if (instance.notchActiveTab == 9) {
    if (d.btPowerToggleArea != nullptr) {
      d.btPowerToggleArea->setPosition(262.0F, 13.0F);
      d.btPowerToggleArea->setSize(40.0F, 22.0F);
      d.btPowerToggleArea->layout(renderer);
    }
    if (d.btSettingsBtn != nullptr) {
      d.btSettingsBtn->layout(renderer);
    }
  }
  // Search tab: lay out search results content so app cards have non-zero bounds.
  if (instance.notchActiveTab == 7 && d.searchResultsList != nullptr) {
    d.searchResultsList->layout(renderer);
  }
  // Scan button hit box: lives in the Sound tab (tab 8) but must be clickable
  // regardless of which tab is active.
  if (d.btScanArea != nullptr) {
    d.btScanArea->setPosition(860.0F, 12.0F);
    d.btScanArea->setSize(92.0F, 28.0F);
    d.btScanArea->layout(renderer);
  }
  // Lay out calendar month navigation arrows so their click hit-boxes are non-zero.
  if (instance.notchActiveTab == 6) {
    if (d.calPrevBtn != nullptr) d.calPrevBtn->layout(renderer);
    if (d.calNextBtn != nullptr) d.calNextBtn->layout(renderer);
  }
  // Center the "No synced lyrics" label in the Music tab's lyrics card.
  // Card is at tab-relative (684, 10), size 282x184. Center label within card (relative coords).
  if (d.musicLyrics != nullptr && d.musicLyricsCard != nullptr) {
    d.musicLyrics->measure(renderer);
    d.musicLyrics->setPosition(
        (282.0F - d.musicLyrics->width()) * 0.5F,
        (184.0F - d.musicLyrics->height()) * 0.5F
    );
  }

  // Lay out the MPRIS artwork images so they have explicit non-zero bounds and
  // the ImageNode texture/frame are bound to this renderer (matches the Control
  // Center media panel pattern). Without this the artwork renders 0x0 (dark box).
  if (d.homeAlbumArt != nullptr) {
    d.homeAlbumArt->setSize(76.0F, 76.0F);
    d.homeAlbumArt->layout(renderer);
  }
  if (d.musicAlbumArt != nullptr) {
    d.musicAlbumArt->setSize(164.0F, 164.0F);
    d.musicAlbumArt->layout(renderer);
  }

  // Layout Shelf pill buttons so their InputArea hit-boxes are non-zero.
  if (instance.notchActiveTab == 4) {
    for (auto* btn : d.shelfPillButtons) {
      if (btn != nullptr) {
        btn->layout(renderer);
      }
    }
  }
  // Ensure Calendar reminder input has explicit size + non-zero hit-box for typing.
  if (instance.notchActiveTab == 6 && d.calReminderInput != nullptr) {
    d.calReminderInput->setSize(568.0F, 36.0F);
    d.calReminderInput->layout(renderer);
  }
}

// Bluetooth device-type -> Noctalia/Tabler glyph name, matching base Noctalia's glyphFor().
inline const char* btDeviceGlyph(BluetoothDeviceKind kind) {
  switch (kind) {
    case BluetoothDeviceKind::Headset:     return "bluetooth-device-headset";
    case BluetoothDeviceKind::Headphones:  return "bluetooth-device-headphones";
    case BluetoothDeviceKind::Earbuds:     return "bluetooth-device-earbuds";
    case BluetoothDeviceKind::Speaker:     return "bluetooth-device-speaker";
    case BluetoothDeviceKind::Microphone:  return "bluetooth-device-microphone";
    case BluetoothDeviceKind::Mouse:       return "bluetooth-device-mouse";
    case BluetoothDeviceKind::Keyboard:    return "bluetooth-device-keyboard";
    case BluetoothDeviceKind::Phone:       return "bluetooth-device-phone";
    case BluetoothDeviceKind::Computer:    return "device-laptop";
    case BluetoothDeviceKind::Gamepad:     return "bluetooth-device-gamepad";
    case BluetoothDeviceKind::Watch:       return "bluetooth-device-watch";
    case BluetoothDeviceKind::Tv:          return "bluetooth-device-tv";
    case BluetoothDeviceKind::Unknown:
    default:                               return "bluetooth-device-generic";
  }
}

void Bar::updateNotchContent(BarInstance& instance) {
  auto& d = instance.notchDashboard;

  // Refresh Shelf cards when a drag-drop or paste staged new files off the main thread.
  if (m_shelfRefreshNeeded.exchange(false) && instance.notchActiveTab == 4) {
    shelfScan();
    updateNotchShelf(instance);
  }

  const auto now = std::chrono::system_clock::now();
  const auto timeT = std::chrono::system_clock::to_time_t(now);
  std::tm tm = {};
  localtime_r(&timeT, &tm);

  // Live date & clock: "Sat 28 Nov   11:21 AM".
  char timeBuf[64];
  std::strftime(timeBuf, sizeof(timeBuf), "%a %d %b   %I:%M %p", &tm);
  if (d.headerClock != nullptr) {
    d.headerClock->setText(timeBuf);
  }

  // Live battery (UPower).
  if (d.headerBatteryPct != nullptr || d.headerBatteryGlyph != nullptr) {
    double pct = 0.0;
    bool charging = false;
    if (m_upower != nullptr) {
      const auto& state = m_upower->state();
      pct = state.percentage;
      charging = (state.state == BatteryState::Charging || state.state == BatteryState::PendingCharge);
    }
    if (d.headerBatteryPct != nullptr) {
      d.headerBatteryPct->setText(std::format("{:.0f}%", pct));
    }
    if (d.headerBatteryGlyph != nullptr) {
      d.headerBatteryGlyph->setColor(ColorSpec{.fixed = charging ? kNotchBatteryGreen : kNotchText});
    }
  }

  // Header action buttons: highlight active-state pills and glyphs.
  const ColorSpec kActiveGlyphColor{.fixed = rgbHex(0xA6B5FF)};
  const ColorSpec kActivePillFill{.fixed = rgbHex(0x222225)};
  for (std::size_t i = 0; i < 5; ++i) {
    bool active = false;
    switch (i) {
      case 0: active = d.notchCaffeineActive; break;
      case 1: active = d.notchEditMode; break;
      case 2: active = instance.notchPinned; break;
      case 3: active = false; break;
      case 4: active = false; break;
    }
    if (d.headerActionButtons[i] != nullptr) {
      d.headerActionButtons[i]->setColor(active ? kActiveGlyphColor : ColorSpec{.fixed = kNotchText});
      d.headerActionButtons[i]->measure(instance.surface->renderTarget().renderer());
    }
    if (d.headerActionActivePills[i] != nullptr) {
      d.headerActionActivePills[i]->setVisible(active);
      d.headerActionActivePills[i]->setFill(active ? kActivePillFill
                                                   : scaleAlpha(ColorSpec{.fixed = kNotchPill}, 0.0F));
    }
  }

  // Live weather (Home tab col 1): temperature, condition, high/low, location, glyph.
  if ((d.homeWeatherTemp != nullptr || d.homeWeatherGlyph != nullptr) && m_weatherService != nullptr
      && m_weatherService->hasData()) {
    const auto& snap = m_weatherService->snapshot();
    const auto& cur = snap.current;
    const double temp = m_weatherService->displayTemperature(cur.temperatureC);
    if (d.homeWeatherTemp != nullptr) {
      d.homeWeatherTemp->setText(std::format("{:.0f}°", temp));
    }
    if (d.homeWeatherCondition != nullptr) {
      d.homeWeatherCondition->setText(m_weatherService->shortDescriptionForCode(cur.weatherCode));
    }
    const std::string highLow = std::format("H {:.0f}°  L {:.0f}°",
                                            m_weatherService->displayTemperature(snap.forecastDays.empty()
                                                                                   ? cur.temperatureC
                                                                                   : snap.forecastDays.front().temperatureMaxC),
                                            m_weatherService->displayTemperature(snap.forecastDays.empty()
                                                                                   ? cur.temperatureC
                                                                                   : snap.forecastDays.front().temperatureMinC));
    if (d.homeWeatherHighLow != nullptr) {
      d.homeWeatherHighLow->setText(highLow);
    }
    if (d.homeWeatherLocation != nullptr) {
      d.homeWeatherLocation->setText(snap.locationName.empty() ? std::string("Unknown") : snap.locationName);
    }
    if (d.homeWeatherGlyph != nullptr) {
      d.homeWeatherGlyph->setGlyph(m_weatherService->glyphForCode(cur.weatherCode, cur.isDay));
    }
  }

  // Live media (Home mini-player + Music tab): now-playing title/artist from MPRIS2.
  // Uses effectiveArtUrl() (same as the Control Center media panel) so YouTube
  // derives the i.ytimg.com maxresdefault thumbnail instead of a tiny/empty artUrl.
  // Queries m_mpris live every frame so track changes, player appearance/disappearance,
  // and playback status changes are reflected with zero restart required.
  std::string mediaTitle, mediaArtist, mediaArtUrl, mediaAlbum, mediaPlayerIdentity;
  bool hasActiveSession = false; // player exists, Playing/Paused, and non-empty title
  if (m_mpris != nullptr) {
    const auto& players = m_mpris->players();
    for (const auto& [busName, info] : players) {
      if (!info.title.empty()
          && (info.playbackStatus == "Playing" || info.playbackStatus == "Paused")) {
        mediaTitle = info.title;
        mediaArtist = joinedArtists(info.artists);
        mediaArtUrl = mpris::effectiveArtUrl(info);
        mediaAlbum = info.album;
        mediaPlayerIdentity = info.identity;
        hasActiveSession = true;
        break;
      }
    }
  }
  if (d.homeMediaTitle != nullptr && !mediaTitle.empty()) {
    d.homeMediaTitle->setText(mediaTitle);
  }
  if (d.homeMediaArtist != nullptr && !mediaArtist.empty()) {
    d.homeMediaArtist->setText(mediaArtist);
  }
  if (d.homeMediaAlbum != nullptr) {
    // Home Column 2 Album line: show the real album when present, otherwise the active
    // player identity (Waterfox / Brave / Firefox ...), and hide entirely when both are
    // empty so the "Album · Track" placeholder never leaks through. When the album line is
    // hidden, shift the title/artist down so the text block stays centered beside the art.
    const bool showAlbum = !mediaAlbum.empty() || !mediaPlayerIdentity.empty();
    if (showAlbum) {
      d.homeMediaAlbum->setText(!mediaAlbum.empty() ? mediaAlbum : mediaPlayerIdentity);
      d.homeMediaAlbum->setVisible(true);
      d.homeMediaTitle->setPosition(104.0F, 26.0F);
      d.homeMediaArtist->setPosition(104.0F, 48.0F);
      d.homeMediaAlbum->setPosition(104.0F, 70.0F);
    } else {
      d.homeMediaAlbum->setVisible(false);
      d.homeMediaTitle->setPosition(104.0F, 32.0F);
      d.homeMediaArtist->setPosition(104.0F, 54.0F);
    }
  }
  if (d.musicTitle != nullptr && !mediaTitle.empty()) {
    d.musicTitle->setText(mediaTitle);
  }
  if (d.musicArtist != nullptr && !mediaArtist.empty()) {
    d.musicArtist->setText(mediaArtist);
  }
  // Music tab Album Name: show the real album when present, otherwise the active
  // player identity (YouTube / Brave / Firefox ...), and hide entirely when both
  // are empty so the "Album Name" placeholder never leaks through.
  if (d.musicAlbum != nullptr) {
    if (!mediaAlbum.empty()) {
      d.musicAlbum->setText(mediaAlbum);
      d.musicAlbum->setVisible(true);
    } else if (!mediaPlayerIdentity.empty()) {
      d.musicAlbum->setText(mediaPlayerIdentity);
      d.musicAlbum->setVisible(true);
    } else {
      d.musicAlbum->setVisible(false);
    }
  }

  // Live MPRIS album art for Home (76x76) and Music (164x164) tabs.
  Renderer& notchRenderer = instance.surface->renderTarget().renderer();
  auto loadNotchArt = [this, &notchRenderer](Image* artImg, const std::string& artUrl,
                                             std::string& lastArtUrl, int targetPx) {
    if (artImg == nullptr) return;
    if (artUrl == lastArtUrl && artImg->hasImage()) return;
    if (artUrl.empty()) {
      if (lastArtUrl != artUrl) {
        lastArtUrl = artUrl;
        artImg->clear(notchRenderer);
        artImg->setVisible(false);
      }
      return;
    }
    const std::string artPath = mpris::resolveArtworkSource(
        m_httpClient, m_pendingArtDownloads, artUrl,
        [this] { /* request redraw via caller */ }, m_aliveGuard
    );
    if (!artPath.empty()) {
      if (artImg->setSourceFile(notchRenderer, artPath, targetPx, true, true)) {
        lastArtUrl = artUrl;          // Only cache after successful load
        artImg->setVisible(true);
      } else {
        artImg->clear(notchRenderer);
        lastArtUrl.clear();           // Don't cache failed load
      }
    } else {
      artImg->clear(notchRenderer);   // Download still pending; keep trying
      lastArtUrl.clear();
    }
  };

  if (d.homeAlbumArt != nullptr) {
    loadNotchArt(d.homeAlbumArt, mediaArtUrl, m_lastHomeArtUrl, 76);
  }
  if (d.musicAlbumArt != nullptr) {
    loadNotchArt(d.musicAlbumArt, mediaArtUrl, m_lastMusicArtUrl, 164);
  }
  // Live sync for Music tab: seek, elapsed/remaining, play/pause, volume.
  const bool musicTabOpen = instance.notchActiveTab == 1;
  if (m_mpris != nullptr) {
    auto ap = m_mpris->activePlayer();
    if (ap.has_value()) {
      // Throttle MPRIS position refresh to once per second (async over D-Bus), polling even when
      // Paused so opening the notch while paused immediately fetches the current Position.
      const auto refreshNow = std::chrono::steady_clock::now();
      if (d.lastMprisPositionRefresh == std::chrono::steady_clock::time_point{}
          || refreshNow - d.lastMprisPositionRefresh >= std::chrono::milliseconds(1000)) {
        m_mpris->refreshPlayerPosition(ap->busName, true);
        d.lastMprisPositionRefresh = refreshNow;
      }
      // Browsers such as Waterfox/Firefox emit Metadata in stages: mpris:length may be 0 on the
      // first signal and only resolve once the stream duration is known. When we have a title but
      // no length yet, re-query Metadata over D-Bus so the duration populates reliably.
      if (musicTabOpen && ap->lengthUs <= 0 && !ap->title.empty()) {
        if (d.lastMusicMetadataRefresh == std::chrono::steady_clock::time_point{}
            || refreshNow - d.lastMusicMetadataRefresh >= std::chrono::milliseconds(1000)) {
          m_mpris->refreshPlayerMetadata(ap->busName);
          d.lastMusicMetadataRefresh = refreshNow;
        }
      }
      // Mirror Control Center's media progress bar: read the player's raw positionUs directly
      // (projectedPositionUs can report 0 for browsers such as Waterfox that don't keep the
      // projection in sync), clamp to the track length, and remember the last known length so
      // browsers that report lengthUs == 0 until metadata loads still show real progress.
      std::int64_t livePositionUs = ap->positionUs;
      if (ap->lengthUs > 0) {
        livePositionUs = std::clamp<std::int64_t>(livePositionUs, 0, ap->lengthUs);
      } else {
        livePositionUs = std::max<std::int64_t>(0, livePositionUs);
      }
      std::int64_t trackLengthUs = ap->lengthUs;
      if (trackLengthUs > 0) {
        d.lastMusicTrackLengthUs = trackLengthUs;
      } else if (d.lastMusicTrackLengthUs > 0) {
        trackLengthUs = d.lastMusicTrackLengthUs;
      }
      const double pos = static_cast<double>(livePositionUs);
      const double len = static_cast<double>(trackLengthUs);
      const bool haveLength = len > 0.0;
      const double progress = haveLength ? (pos / len) : 0.0;
      if (d.musicSeek != nullptr && !d.musicSeek->dragging()) {
        d.musicSeek->setValue(progress);
      }
      if (d.musicElapsed != nullptr) {
        // Show elapsed (MM:SS) whenever the player reports a non-zero position, even if the
        // duration has not resolved yet (browsers may report lengthUs == 0 while playing).
        const int posSec = static_cast<int>(pos / 1'000'000);
        const int posMin = posSec / 60;
        const int posSecRem = posSec % 60;
        d.musicElapsed->setText(std::format("{:02d}:{:02d}", posMin, posSecRem));
      }
      if (d.musicRemaining != nullptr && haveLength) {
        // Only show remaining (-MM:SS) once the track length is known; avoid flashing
        // -00:00 / negative values while lengthUs is still 0.
        const int remSec = static_cast<int>((len - pos) / 1'000'000);
        const int remMin = remSec / 60;
        const int remSecRem = remSec % 60;
        d.musicRemaining->setText(std::format("-{:02d}:{:02d}", remMin, remSecRem));
      }
      const bool paused = (ap->playbackStatus == "Paused" || ap->playbackStatus == "Stopped");
      if (d.musicPlayPause != nullptr) {
        d.musicPlayPause->setGlyph(paused ? "player-play" : "player-pause");
      }
      if (d.musicVolume != nullptr && !d.musicVolume->dragging()) {
        d.musicVolume->setValue(std::clamp(ap->volume, 0.0, 1.0));
      }
      if (d.musicVolumeMuteGlyph != nullptr) {
        d.musicVolumeMuteGlyph->setGlyph(ap->volume > 0.0 ? "volume" : "volume-off");
      }
      if (d.musicVolumePct != nullptr) {
        d.musicVolumePct->setText(std::format("{:.0f}%", ap->volume * 100.0));
      }
    }
  }

  // Music tab volume fallback from system audio when no MPRIS player is active.
  const bool mprisActive = (m_mpris != nullptr && m_mpris->activePlayer().has_value());
  if (d.musicVolume != nullptr && m_audio != nullptr && !mprisActive && !d.musicVolume->dragging()) {
    const auto* sink = m_audio->defaultSink();
    if (sink != nullptr) {
      d.musicVolume->setValue(std::clamp(static_cast<double>(sink->volume), 0.0, 1.0));
    }
  }
  if (d.musicVolumeMuteGlyph != nullptr && m_audio != nullptr && !mprisActive) {
    const auto* sink = m_audio->defaultSink();
    const bool muted = sink != nullptr && sink->muted;
    d.musicVolumeMuteGlyph->setGlyph(muted ? "volume-off" : "volume");
  }
  if (d.musicVolumePct != nullptr && m_audio != nullptr && !mprisActive) {
    const auto* sink = m_audio->defaultSink();
    if (sink != nullptr) {
      d.musicVolumePct->setText(std::format("{:.0f}%", sink->volume * 100.0));
    }
  }

  // ---- Idle state: Home Column 2 mini-player ----
  // Hide media controls + show "Nothing Playing / Idle" when no active session;
  // show media controls + hide idle group when a session is active.
  const bool wantHomeIdle = !hasActiveSession;
  if (d.homeIdleGroup != nullptr && d.homeMediaIdle != wantHomeIdle) {
    d.homeMediaIdle = wantHomeIdle;
    d.homeIdleGroup->setVisible(wantHomeIdle);
    const bool showMedia = !wantHomeIdle;
    if (d.homeAlbumArt != nullptr) d.homeAlbumArt->setVisible(showMedia);
    if (d.homeMediaTitle != nullptr) d.homeMediaTitle->setVisible(showMedia);
    if (d.homeMediaArtist != nullptr) d.homeMediaArtist->setVisible(showMedia);
    if (d.homeMediaPrev != nullptr) d.homeMediaPrev->setVisible(showMedia);
    if (d.homeMediaPlayPause != nullptr) d.homeMediaPlayPause->setVisible(showMedia);
    if (d.homeMediaNext != nullptr) d.homeMediaNext->setVisible(showMedia);
    if (d.homeMediaVolume != nullptr) d.homeMediaVolume->setVisible(showMedia);
    if (d.homeMediaVolumePct != nullptr) d.homeMediaVolumePct->setVisible(showMedia);
    if (d.homeMediaVolIcon != nullptr) d.homeMediaVolIcon->setVisible(showMedia);
  }

  // ---- Idle state: Music tab ----
  // Hide media controls + show "Nothing Playing / Idle" when no active session (Stopped / Closed /
  // Empty Title); show media controls + hide idle group when Playing or Paused with non-empty title.
  const bool wantMusicIdle = !hasActiveSession;
  if (d.musicIdleGroup != nullptr && d.musicIdle != wantMusicIdle) {
    d.musicIdle = wantMusicIdle;
    d.musicIdleGroup->setVisible(wantMusicIdle);
    const bool showMedia = !wantMusicIdle;
    // Hide/show normal music controls.
    if (d.musicAlbumArt != nullptr) d.musicAlbumArt->setVisible(showMedia);
    if (d.musicTitle != nullptr) d.musicTitle->setVisible(showMedia);
    if (d.musicArtist != nullptr) d.musicArtist->setVisible(showMedia);
    if (d.musicAlbum != nullptr) d.musicAlbum->setVisible(showMedia);
    if (d.musicSeek != nullptr) d.musicSeek->setVisible(showMedia);
    if (d.musicElapsed != nullptr) d.musicElapsed->setVisible(showMedia);
    if (d.musicRemaining != nullptr) d.musicRemaining->setVisible(showMedia);
    if (d.musicTransportShuffle != nullptr) d.musicTransportShuffle->setVisible(showMedia);
    if (d.musicTransportPrev != nullptr) d.musicTransportPrev->setVisible(showMedia);
    if (d.musicTransportPlayPause != nullptr) d.musicTransportPlayPause->setVisible(showMedia);
    if (d.musicTransportNext != nullptr) d.musicTransportNext->setVisible(showMedia);
    if (d.musicTransportRepeat != nullptr) d.musicTransportRepeat->setVisible(showMedia);
    if (d.musicVolumeMuteGlyph != nullptr) d.musicVolumeMuteGlyph->setVisible(showMedia);
    if (d.musicVolume != nullptr) d.musicVolume->setVisible(showMedia);
    if (d.musicVolumePct != nullptr) d.musicVolumePct->setVisible(showMedia);
    if (wantMusicIdle) {
      // Clear artwork, reset timestamps, set idle text.
      if (d.musicAlbumArt != nullptr) {
        d.musicAlbumArt->clear(notchRenderer);
        d.musicAlbumArt->setVisible(false);
        m_lastMusicArtUrl.clear();
      }
      if (d.musicTitle != nullptr) d.musicTitle->setText("Nothing Playing");
      if (d.musicArtist != nullptr) d.musicArtist->setText("Idle");
      if (d.musicAlbum != nullptr) d.musicAlbum->setVisible(false);
      if (d.musicSeek != nullptr) d.musicSeek->setValue(0.0F);
      if (d.musicElapsed != nullptr) d.musicElapsed->setText("00:00");
      if (d.musicRemaining != nullptr) d.musicRemaining->setText("-00:00");
      if (d.musicPlayPause != nullptr) d.musicPlayPause->setGlyph("media-play");
    } else if (!mediaTitle.empty()) {
      // Session is active: ensure Music tab shows real info (already set above).
      // Re-show artwork if hidden.
      if (d.musicAlbumArt != nullptr && !d.musicAlbumArt->hasImage() && !mediaArtUrl.empty()) {
        d.musicAlbumArt->setVisible(true);
      }
    }
  }

  // Fix 6: sync Column 1's large clock & full date with live system time every tick.
  if (d.homeTime != nullptr) {
    char timeOnly[16];
    std::strftime(timeOnly, sizeof(timeOnly), "%I:%M %p", &tm);
    d.homeTime->setText(timeOnly);
  }
  if (d.homeDate != nullptr) {
    char dateFull[64];
    std::strftime(dateFull, sizeof(dateFull), "%A, %d %B", &tm);
    d.homeDate->setText(dateFull);
  }

  // Fix 3: live MPRIS wiring for the mini media player (progress, play/pause glyph, volume).
  if (m_mpris != nullptr) {
    auto ap = m_mpris->activePlayer();
    if (ap.has_value()) {
      if (d.homeMediaPlayPause != nullptr) {
        const bool paused = (ap->playbackStatus == "Paused" || ap->playbackStatus == "Stopped");
        d.homeMediaPlayPause->setGlyph(paused ? "player-play" : "player-pause");
      }
      if (d.homeMediaVolume != nullptr && !d.homeMediaVolume->dragging()) {
        d.homeMediaVolume->setValue(ap->volume);
      }
      if (d.homeMediaVolumePct != nullptr) {
        d.homeMediaVolumePct->setText(std::format("{:.0f}%", ap->volume * 100.0));
      }
    }
  }

  // Fallback: sync mini-player volume/readout from system audio when no MPRIS player is active.
  if (d.homeMediaVolume != nullptr && m_audio != nullptr && !mprisActive && !d.homeMediaVolume->dragging()) {
    const auto* sink = m_audio->defaultSink();
    if (sink != nullptr) {
      d.homeMediaVolume->setValue(static_cast<double>(sink->volume));
    }
  }
  if (d.homeMediaVolumePct != nullptr && m_audio != nullptr && !mprisActive) {
    const auto* sink = m_audio->defaultSink();
    if (sink != nullptr) {
      d.homeMediaVolumePct->setText(std::format("{:.0f}%", sink->volume * 100.0));
    }
  }

  // Column 3 Audio Output slider, mute icon, and percentage sync.
  if (d.homeVolumeSlider != nullptr && m_audio != nullptr && !d.homeVolumeSlider->dragging()) {
    const auto* sink = m_audio->defaultSink();
    if (sink != nullptr) {
      d.homeVolumeSlider->setValue(std::clamp(static_cast<double>(sink->volume), 0.0, 1.0));
    }
  }
  if (d.homeVolumePct != nullptr && m_audio != nullptr) {
    const auto* sink = m_audio->defaultSink();
    if (sink != nullptr) {
      d.homeVolumePct->setText(std::format("{:.0f}%", sink->volume * 100.0));
    }
  }
  if (d.homeVolumeMuteGlyph != nullptr && m_audio != nullptr) {
    const auto* sink = m_audio->defaultSink();
    const bool muted = sink != nullptr && sink->muted;
    d.homeVolumeMuteGlyph->setGlyph(muted ? "volume-off" : "volume");
  }

  // Column 3 Microphone Input slider, mute icon, and percentage sync.
  if (d.homeMicSlider != nullptr && m_audio != nullptr && !d.homeMicSlider->dragging()) {
    const auto* src = m_audio->defaultSource();
    if (src != nullptr) {
      d.homeMicSlider->setValue(static_cast<double>(src->volume));
    }
  }
  if (d.homeMicPct != nullptr && m_audio != nullptr) {
    const auto* src = m_audio->defaultSource();
    if (src != nullptr) {
      d.homeMicPct->setText(std::format("{:.0f}%", src->volume * 100.0));
    }
  }
  if (d.homeMicMuteGlyph != nullptr && m_audio != nullptr) {
    const auto* src = m_audio->defaultSource();
    const bool muted = src != nullptr && src->muted;
    d.homeMicMuteGlyph->setGlyph(muted ? "microphone-off" : "microphone");
  }

  // Real active PipeWire output sink name for the Column 3 sink pill.
  if (d.homeSink != nullptr && m_audio != nullptr) {
    const auto* sink = m_audio->defaultSink();
    d.homeSink->setText(sink != nullptr ? audioDeviceLabel(*sink) : std::string("Default Output"));
  }

  // Live sync: Column 3 volume slider & readout (skip setValue while dragging).
  if (m_audio != nullptr) {
    const auto* sink = m_audio->defaultSink();
    if (d.homeVolumeSlider != nullptr && sink != nullptr && !d.homeVolumeSlider->dragging()) {
      d.homeVolumeSlider->setValue(std::clamp(static_cast<double>(sink->volume), 0.0, 1.0));
    }
    if (d.homeVolumePct != nullptr && sink != nullptr) {
      d.homeVolumePct->setText(std::format("{:.0f}%", sink->volume * 100.0));
    }
  }

  // Live sync: Column 3 brightness slider & readout (skip setValue while dragging).
  if (m_brightness != nullptr) {
    const auto& displays = m_brightness->displays();
    const BrightnessDisplay* disp = nullptr;
    for (const auto& d2 : displays) {
      if (d2.controllable) { disp = &d2; break; }
    }
    if (disp == nullptr && !displays.empty()) {
      disp = &displays.front();
    }
    float bright = disp != nullptr ? disp->brightness : 0.0F;
    if (d.homeBrightnessSlider != nullptr && !d.homeBrightnessSlider->dragging()) {
      d.homeBrightnessSlider->setValue(static_cast<double>(bright));
    }
    if (d.homeBrightnessPct != nullptr) {
      d.homeBrightnessPct->setText(std::format("{:.0f}%", bright * 100.0));
    }
  }

  // Clipboard tab: delegate to Noctalia's native ClipboardPanel (search, list,
  // thumbnails, copy/pin/delete buttons, clear button, scrolling — all native).
  const std::size_t activeTab = instance.notchActiveTab;
  if (activeTab == 2) {
    if (m_clipboard == nullptr || m_clipboardPanel == nullptr) {
      if (d.clipboardPlaceholder != nullptr) {
        d.clipboardPlaceholder->setVisible(true);
      }
      return;
    }
    Renderer& cardRenderer = instance.surface->renderTarget().renderer();
    m_clipboardPanel->layout(cardRenderer, kNotchContentW, kNotchContentH);
    m_clipboardPanel->update(cardRenderer);
  }

  // Alerts tab: populate live notification cards when the tab is active.
  // Cards are rendered inside d.alertsList (the scrollable container below the header).
  if (activeTab == 3 && m_notifications != nullptr) {
    const auto& notifs = m_notifications->all();

    // Rebuild only when the notification list actually changed.
    const std::uint64_t serial = m_notifications->changeSerial();
    if (serial == d.notificationsLastSerial && !d.alertsCards.empty()) {
      return;
    }
    d.notificationsLastSerial = serial;

    // Update the "N notifications" header label.
    if (d.alertsUnread != nullptr) {
      d.alertsUnread->setText(std::format("{} notifications", notifs.size()));
    }

    // Remove previously added alert cards from the list container.
    for (auto* card : d.alertsCards) {
      d.alertsList->removeChild(card);
    }
    d.alertsCards.clear();

    // Show empty state when there are no notifications.
    if (notifs.empty()) {
      auto emptyLabel = ui::label({.text = "No notifications", .fontSize = 13.0F,
                                   .color = ColorSpec{.fixed = kNotchTextMuted}});
      emptyLabel->setPosition(kNotchContentW * 0.5F - 70.0F, kNotchContentH * 0.5F - 34.0F - 6.5F);
      d.tabs[3]->addChild(std::move(emptyLabel));
      return;
    }

    // Clamp scroll index: 0 .. max(0, totalNotifications - 3) (3 visible cards).
    if (d.notificationsScrollIndex < 0) d.notificationsScrollIndex = 0;
    const int maxScroll = std::max(0, static_cast<int>(notifs.size()) - 3);
    if (d.notificationsScrollIndex > maxScroll) d.notificationsScrollIndex = maxScroll;

    // Jet-black notification cards: h=66, radius 12, 1px #2B2B2F border,
    // y = 0 + row * 74 inside d.alertsList (2 full cards + peeking 3rd card).
    const float cardY0 = 0.0F;
    const float cardH = 66.0F;
    const float cardStep = 74.0F;
    const float iconPx = 20.0F;
    const float iconX = 16.0F;
    const float textX = 50.0F;

    Renderer& cardRenderer = instance.surface->renderTarget().renderer();
    int visibleRow = 0;
    for (std::size_t i = static_cast<size_t>(d.notificationsScrollIndex);
         i < notifs.size() && visibleRow < 3; ++i, ++visibleRow) {
      const auto& n = notifs[i];

      auto card = ui::box({.fill = ColorSpec{.fixed = kNotchCard},
                           .border = ColorSpec{.fixed = kNotchHairline}, .borderWidth = 1.0F,
                           .radius = 12.0F, .width = 952.0F, .height = cardH});
      card->setPosition(16.0F, cardY0 + static_cast<float>(visibleRow) * cardStep);
      auto* cardPtr = static_cast<Box*>(d.alertsList->addChild(std::move(card)));
      d.alertsCards.push_back(cardPtr);

      // Left app icon or bell glyph (20px) at x=16, y=23.
      auto appIcon = ui::image({.fit = ImageFit::Cover, .radius = 6.0F,
                                .width = iconPx, .height = iconPx});
      appIcon->setPosition(iconX, 23.0F);
      auto* appIconImage = static_cast<Image*>(cardPtr->addChild(std::move(appIcon)));
      if (!n.icon.has_value() || n.icon.value().empty()) {
        auto bellGlyph = ui::glyph({.glyph = "bell", .glyphSize = 20.0F,
                                    .color = ColorSpec{.fixed = kNotchText}});
        bellGlyph->setPosition(iconX, 23.0F);
        cardPtr->addChild(std::move(bellGlyph));
      } else {
        appIconImage->setSourceFileAsync(cardRenderer, *m_asyncTextures, n.icon.value(), 48);
      }

      // Relative timestamp (e.g. "2 min ago").
      std::string timeStr;
      if (n.receivedWallClock.has_value()) {
        timeStr = formatTimeAgo(*n.receivedWallClock);
      } else {
        timeStr = "now";
      }

      // Line 1: "<App Name> · <relative time>" at x=50, y=8.
      auto appTimeLabel = ui::label({.text = n.appName + " · " + timeStr, .fontSize = 11.0F,
                                     .color = ColorSpec{.fixed = kNotchTextMuted}});
      appTimeLabel->setPosition(textX, 8.0F);
      cardPtr->addChild(std::move(appTimeLabel));

      // Line 2: summary (bold, primary) at x=50, y=24.
      auto summaryLabel = ui::label({.text = n.summary, .fontSize = 13.0F,
                                     .fontWeight = FontWeight::Bold,
                                     .color = ColorSpec{.fixed = kNotchText},
                                     .maxWidth = 840.0F, .maxLines = 1, .ellipsize = TextEllipsize::End});
      summaryLabel->setPosition(textX, 24.0F);
      cardPtr->addChild(std::move(summaryLabel));

      // Line 3: body (muted) at x=50, y=42.
      if (!n.body.empty()) {
        auto bodyLabel = ui::label({.text = n.body, .fontSize = 12.0F,
                                    .color = ColorSpec{.fixed = kNotchTextMuted},
                                    .maxWidth = 840.0F, .maxLines = 1, .ellipsize = TextEllipsize::End});
        bodyLabel->setPosition(textX, 42.0F);
        cardPtr->addChild(std::move(bodyLabel));
      }

      // Right-aligned x dismiss button: 26x26 hover pill at x=912, y=20.
      auto dismissBox = ui::box({.fill = ColorSpec{.fixed = kNotchCard},
                                 .radius = 13.0F, .width = 26.0F, .height = 26.0F});
      dismissBox->setPosition(912.0F, 20.0F);
      auto* dismissBoxPtr = static_cast<Box*>(cardPtr->addChild(std::move(dismissBox)));

      auto dismissHover = ui::box({.fill = ColorSpec{.fixed = kNotchPill},
                                   .radius = 13.0F, .width = 26.0F, .height = 26.0F,
                                   .visible = false});
      dismissHover->setPosition(0.0F, 0.0F);
      auto* dismissHoverPtr = static_cast<Box*>(dismissBoxPtr->addChild(std::move(dismissHover)));

      auto dismissGlyph = ui::glyph({.glyph = "x", .glyphSize = 13.0F,
                                     .color = ColorSpec{.fixed = kNotchText}});
      dismissGlyph->setPosition(912.0F + (26.0F - 13.0F) * 0.5F,
                                20.0F + (26.0F - 13.0F) * 0.5F);
      cardPtr->addChild(std::move(dismissGlyph));

      // Topmost InputArea hit-box (added last so it's above the glyph), laid out for click hits.
      auto dismissArea = ui::inputArea({.x = 912.0F, .y = 20.0F, .width = 26.0F, .height = 26.0F,
                                        .onEnter = [dismissHoverPtr](const InputArea::PointerData&) {
                                          dismissHoverPtr->setVisible(true);
                                        },
                                        .onLeave = [dismissHoverPtr]() { dismissHoverPtr->setVisible(false); },
                                        .onClick = [this, id = n.id, &d](const InputArea::PointerData&) {
                                          if (m_notifications != nullptr) {
                                            m_notifications->close(id);
                                          }
                                          d.notificationsSnapshotHash = "0"; // force immediate re-render
                                        }});
      cardPtr->addChild(std::move(dismissArea));
    }
  }

  // Shelf tab: populate staged file cards when the tab is active.
  if (activeTab == 4) {
    shelfScan();
    updateNotchShelf(instance);
  }

  // Tab 5 — Notes: load notes.json, render via VirtualGridView for smooth scrolling.
  if (activeTab == 5 && d.notesQuickInput != nullptr && d.notesGrid != nullptr && d.notesAdapter != nullptr) {
    if (d.notesListContainer != nullptr) {
      d.notesListContainer->setPosition(16.0F, 44.0F);
      d.notesListContainer->setSize(952.0F, 120.0F);
    }
    const std::filesystem::path notesJsonPath = m_shelfDir.parent_path() / "notes.json";

    // Load notes from notes.json.
    std::vector<std::pair<std::string, std::string>> loadedNotes;
    std::vector<bool> loadedPinned;
    {
      std::ifstream ifs(notesJsonPath);
      if (ifs) {
        std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        std::size_t pos = 0;
        while ((pos = content.find("\"text\"", pos)) != std::string::npos) {
          std::size_t colon = content.find(':', pos);
          std::size_t q1 = content.find('"', colon + 1);
          std::size_t q2 = content.find('"', q1 + 1);
          if (q1 != std::string::npos && q2 != std::string::npos) {
            std::string noteText = content.substr(q1 + 1, q2 - q1 - 1);
            std::string noteTs;
            std::size_t tsPos = content.find("\"timestamp\"", q2);
            if (tsPos != std::string::npos) {
              std::size_t tcolon = content.find(':', tsPos);
              std::size_t tq1 = content.find('"', tcolon + 1);
              std::size_t tq2 = content.find('"', tq1 + 1);
              if (tq1 != std::string::npos && tq2 != std::string::npos) {
                noteTs = content.substr(tq1 + 1, tq2 - tq1 - 1);
              }
            }
            bool pinned = false;
            std::size_t pPos = content.find("\"pinned\"", q2);
            if (pPos != std::string::npos && pPos < content.find("\"text\"", q2 + 1)) {
              std::size_t pcolon = content.find(':', pPos);
              std::size_t pval = content.find_first_not_of(" \t\n\r", pcolon + 1);
              if (pval != std::string::npos && content[pval] == 't') {
                pinned = true;
              }
            }
            loadedNotes.emplace_back(std::move(noteText), std::move(noteTs));
            loadedPinned.push_back(pinned);
          }
          pos = q2 + 1;
        }
      }
    }

    // Pinned notes first (stable), then newest-first.
    {
      std::vector<std::size_t> order(loadedNotes.size());
      std::iota(order.begin(), order.end(), std::size_t{0});
      std::stable_sort(order.begin(), order.end(),
                       [&](std::size_t a, std::size_t b) {
                         return loadedPinned[a] && !loadedPinned[b];
                       });
      std::vector<std::pair<std::string, std::string>> sortedNotes;
      std::vector<bool> sortedPinned;
      sortedNotes.reserve(loadedNotes.size());
      sortedPinned.reserve(loadedPinned.size());
      for (std::size_t idx : order) {
        sortedNotes.push_back(std::move(loadedNotes[idx]));
        sortedPinned.push_back(loadedPinned[idx]);
      }
      loadedNotes = std::move(sortedNotes);
      loadedPinned = std::move(sortedPinned);
    }

    // Compute snapshot hash (note content only — scroll position excluded so scrolling
    // does not force a full widget rebuild).
    std::string newHash;
    for (std::size_t i = 0; i < loadedNotes.size(); ++i) {
      newHash += loadedNotes[i].first + "|" + loadedNotes[i].second + "|" +
                 (loadedPinned[i] ? "1" : "0") + ";";
    }
    const bool contentChanged = (newHash != d.notesSnapshotHash);
    if (contentChanged) {
      d.notesSnapshotHash = newHash;
      d.notesEntries = std::move(loadedNotes);
      d.notesPinned = std::move(loadedPinned);

      // Update adapter with new data and notify grid.
      if (auto* adapter = static_cast<NotesListAdapter*>(d.notesAdapter)) {
        adapter->setRenderer(&instance.surface->renderTarget().renderer());
      }
      d.notesGrid->notifyDataChanged();
    }

    // Show/hide empty state when no notes.
    if (d.notesEmptyLabel != nullptr) {
      d.notesEmptyLabel->setVisible(d.notesEntries.empty());
      d.notesEmptyLabel->setParticipatesInLayout(d.notesEntries.empty());
    }

    // Ensure grid is visible when there are notes, hidden when empty.
    if (d.notesGrid != nullptr) {
      d.notesGrid->setVisible(!d.notesEntries.empty());
      d.notesGrid->setParticipatesInLayout(!d.notesEntries.empty());
    }
  }

  // Tab 6 — Calendar: live month label + reminder list for selected date.
  if (activeTab == 6 && d.calMonthLabel != nullptr && d.calSelectedDateLabel != nullptr
      && d.calReminderList != nullptr) {
    static constexpr const char* kMonthNames[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                                     "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    d.calMonthLabel->setText(std::format("{} {}", kMonthNames[d.calMonth - 1], d.calYear));
    // Center month label within x=48..292.
    d.calMonthLabel->measure(instance.surface->renderTarget().renderer());
    d.calMonthLabel->setPosition(54.0F + (302.0F - 54.0F - d.calMonthLabel->width()) * 0.5F, 15.0F);

    // Selected date header.
    std::tm selTm = {};
    selTm.tm_year = d.calYear - 1900;
    selTm.tm_mon = d.calMonth - 1;
    selTm.tm_mday = d.calSelectedDay > 0 ? d.calSelectedDay : 1;
    std::mktime(&selTm);
    char dateBuf[64];
    std::strftime(dateBuf, sizeof(dateBuf), "%A, %d %b %Y", &selTm);
    d.calSelectedDateLabel->setText(dateBuf);

    // Load reminders for selected date.
    auto key = std::format("{:04d}-{:02d}-{:02d}", d.calYear, d.calMonth,
                           d.calSelectedDay > 0 ? d.calSelectedDay : 1);
    std::filesystem::path remindersPath = m_shelfDir.parent_path() / "calendar_reminders.json";
    std::vector<CalReminder> reminders;
    {
      std::ifstream ifs(remindersPath);
      if (ifs) {
        std::string content((std::istreambuf_iterator<char>(ifs)),
                            std::istreambuf_iterator<char>());
        reminders = parseCalRemindersForDate(content, key);
      }
    }

    // Compute snapshot hash (text + timestamp, so edits/timestamps are tracked).
    std::string newHash;
    for (const auto& r : reminders) newHash += r.text + "|" + r.createdAt + ";";
    if (newHash != d.calRemindersSnapshotHash) {
      d.calRemindersSnapshotHash = newHash;

      // Clear ALL children of the scroll view content (rows + trash buttons).
      while (!d.calReminderList->content()->children().empty()) {
        d.calReminderList->content()->removeChild(d.calReminderList->content()->children().front().get());
      }
      d.calReminderRows.clear();
      d.calReminderTextLabels.clear();
      d.calReminderExpanded.clear();

      d.calReminderList->content()->setGap(4.0F);
      for (int i = static_cast<int>(reminders.size()) - 1; i >= 0; --i) {
        const std::size_t idx = static_cast<std::size_t>(i);
        const bool expanded = d.calReminderExpanded.contains(idx);
        const float rowH = expanded ? 88.0F : 44.0F;
        // Row: [text + timestamp column] [trash button].
        auto row = ui::row({.align = FlexAlign::Center, .justify = FlexJustify::SpaceBetween,
                            .paddingH = 16.0F, .fill = ColorSpec{.fixed = kNotchCard},
                            .radius = 6.0F, .border = ColorSpec{.fixed = kNotchHairline},
                            .borderWidth = 1.0F, .width = 568.0F, .height = rowH});
        auto* rowPtr = static_cast<Flex*>(d.calReminderList->content()->addChild(std::move(row)));
        d.calReminderRows.push_back(rowPtr);

        // Left column: reminder text on top, timestamp below.
        auto col = ui::column({.align = FlexAlign::Start, .gap = 2.0F,
                               .width = 440.0F});
        auto* colPtr = static_cast<Flex*>(rowPtr->addChild(std::move(col)));

        auto textLbl = ui::label({.text = reminders[idx].text, .fontSize = 12.0F,
                                   .color = ColorSpec{.fixed = kNotchText},
                                   .maxWidth = 400.0F, .maxLines = expanded ? 0 : 1,
                                   .ellipsize = TextEllipsize::End});
        auto* textLblPtr = static_cast<Label*>(colPtr->addChild(std::move(textLbl)));
        d.calReminderTextLabels.push_back(textLblPtr);

        // Text click area: toggles expanded/collapsed preview.
        ui::InputAreaProps textAreaProps;
        textAreaProps.width = 400.0F;
        textAreaProps.height = expanded ? 72.0F : 28.0F;
        textAreaProps.participatesInLayout = false;
        textAreaProps.onClick = [this, &d, idx](const InputArea::PointerData&) {
          if (d.calReminderExpanded.contains(idx)) {
            d.calReminderExpanded.erase(idx);
          } else {
            d.calReminderExpanded.insert(idx);
          }
          d.calRemindersSnapshotHash = "0";
        };
        auto textArea = ui::inputArea(textAreaProps);
        textArea->setPosition(0.0F, 0.0F);
        colPtr->addChild(std::move(textArea));

        std::string ts = formatCalReminderTimestamp(reminders[idx].createdAt);
        if (!ts.empty()) {
          auto tsLbl = ui::label({.text = ts, .fontSize = 10.0F,
                                   .color = ColorSpec{.fixed = kNotchTextMuted},
                                   .maxWidth = 400.0F, .maxLines = 1,
                                   .ellipsize = TextEllipsize::End});
          colPtr->addChild(std::move(tsLbl));
        }

        auto trashBtn = this->makeHoverButton(instance, "trash", nullptr,
                                              [this, &d, key, reminderText = reminders[idx].text,
                                               reminderTs = reminders[idx].createdAt]() {
                                                // Remove reminder from calendar_reminders.json.
                                                std::filesystem::path trashRemindersPath =
                                                    m_shelfDir.parent_path() /
                                                    "calendar_reminders.json";
                                                std::string content;
                                                {
                                                  std::ifstream ifs(trashRemindersPath);
                                                  if (ifs) {
                                                    content = std::string(
                                                        (std::istreambuf_iterator<char>(ifs)),
                                                        std::istreambuf_iterator<char>());
                                                  }
                                                }
                                                // Load all reminders, drop the matching one
                                                // (by text + created_at), and save back.
                                                std::map<std::string, std::vector<CalReminder>> all;
                                                {
                                                  std::ifstream ifs(trashRemindersPath);
                                                  if (ifs) {
                                                    std::string allContent(
                                                        (std::istreambuf_iterator<char>(ifs)),
                                                        std::istreambuf_iterator<char>());
                                                    all = parseAllCalReminders(allContent);
                                                  }
                                                }
                                                auto& items = all[key];
                                                items.erase(std::remove_if(items.begin(), items.end(),
                                                    [&](const CalReminder& r) {
                                                      return r.text == reminderText && r.createdAt == reminderTs;
                                                    }),
                                                    items.end());
                                                if (items.empty()) all.erase(key);
                                                std::ofstream ofs(trashRemindersPath);
                                                if (ofs) {
                                                  ofs << serializeCalReminders(all);
                                                }
                                                d.calRemindersSnapshotHash = "0";
                                              },
                                              22.0F, 22.0F);
        rowPtr->addChild(std::move(trashBtn));
      }
      d.calReminderList->layout(instance.surface->renderTarget().renderer());
    }
  }

  // Tab 8 — Sound / Per-App Audio: live sync master volume & mute from PipeWire.
  if (activeTab == 8 && m_audio != nullptr) {
    const auto* sink = m_audio->defaultSink();
    const auto* source = m_audio->defaultSource();

    if (sink != nullptr) {
      if (d.soundMasterVolume != nullptr && !d.soundMasterVolume->dragging()) {
        d.soundMasterVolume->setValue(std::clamp(sink->volume, 0.0f, 1.0f));
      }
      if (d.soundMasterMuteGlyph != nullptr) {
        d.soundMasterMuteGlyph->setGlyph(sink->muted ? "volume-off" : "volume");
      }
      if (d.soundMasterPct != nullptr) {
        d.soundMasterPct->setText(std::format("{:.0f}", sink->volume * 100.0));
      }
      if (d.soundSinkName != nullptr) {
        d.soundSinkName->setText(audioDeviceLabel(*sink));
      }
    }
    if (source != nullptr && d.soundMicMuteGlyph != nullptr) {
      d.soundMicMuteGlyph->setGlyph(source->muted ? "microphone-off" : "microphone");
    }
  }

  // Tab 8 — Collapsed-by-default application groups for audio streams.
  if (activeTab == 8 && m_audio != nullptr && d.soundStreamList != nullptr) {
    Renderer& renderer = instance.surface->renderTarget().renderer();
    const auto& playbackStreams = m_audio->state().programOutputs;
    const auto& recordingStreams = m_audio->state().sourceOutputs;

    // Flatten all streams (playback + recording) into one list, each tagged with its kind.
    struct StreamEntry {
      const AudioNode* node = nullptr;
      bool isRecording = false;
    };
    std::vector<StreamEntry> allStreams;
    allStreams.reserve(playbackStreams.size() + recordingStreams.size());
    for (const auto& s : playbackStreams) {
      allStreams.push_back(StreamEntry{&s, false});
    }
    for (const auto& s : recordingStreams) {
      allStreams.push_back(StreamEntry{&s, true});
    }

    // Sort by application name for stable ordering.
    std::ranges::sort(allStreams, [](const StreamEntry& a, const StreamEntry& b) {
      const std::string& na = a.node->applicationName.empty() ? a.node->name : a.node->applicationName;
      const std::string& nb = b.node->applicationName.empty() ? b.node->name : b.node->applicationName;
      return na < nb;
    });

    // Change hash covering all streams (structure-only; volume changes are applied
    // to existing sliders without rebuilding).
    std::string newHash;
    for (const auto& e : allStreams) {
      newHash += std::string(e.isRecording ? "R" : "P") + ":" + e.node->name + "|" + std::to_string(e.node->id)
                 + ":" + (e.node->muted ? "1" : "0") + ";";
    }

    // Group streams by application name (needed for both rebuild and refresh).
    struct AppGroup {
      std::string name;
      std::vector<std::size_t> streamIndices;
    };
    std::vector<AppGroup> appGroups;
    for (std::size_t i = 0; i < allStreams.size(); ++i) {
      const auto& e = allStreams[i];
      const std::string& appName = e.node->applicationName.empty() ? e.node->name : e.node->applicationName;
      bool found = false;
      for (auto& g : appGroups) {
        if (g.name == appName) {
          g.streamIndices.push_back(i);
          found = true;
          break;
        }
      }
      if (!found) {
        appGroups.push_back({appName, {i}});
      }
    }

    if (newHash != d.soundStreamSnapshotHash) {
      // Do not tear down slider widgets mid-drag: rebuilding destroys drag capture.
      bool anyDragging = false;
      for (auto* slider : d.soundStreamSliders) {
        if (slider != nullptr && slider->dragging()) {
          anyDragging = true;
          break;
        }
      }
      // Also check group master sliders.
      for (auto& g : d.soundGroups) {
        if (g.masterSlider != nullptr && g.masterSlider->dragging()) {
          anyDragging = true;
          break;
        }
      }
      if (anyDragging) {
        return;
      }
      d.soundStreamSnapshotHash = newHash;

      // Show/hide empty-state label based on whether streams exist.
      if (d.soundEmptyLabel != nullptr) {
        d.soundEmptyLabel->setVisible(allStreams.empty());
      }

      // Clear old rows.
      for (auto* row : d.soundStreamRows) {
        d.soundStreamList->removeChild(row);
      }
      d.soundStreamRows.clear();
      d.soundStreamSliders.clear();

      // Save collapsed states by rep busName before clearing groups.
      std::unordered_map<std::string, bool> savedCollapsed;
      for (const auto& g : d.soundGroups) {
        if (!g.busName.empty()) {
          savedCollapsed[g.busName] = g.collapsed;
        }
      }
      d.soundGroups.clear();

      const float rowY0 = 0.0F;
      const float rowH = 42.0F;
      const float rowStride = 52.0F;
      const float rowX = 0.0F;
      const float rowW = 952.0F;
      const int maxVisible = 3;

      d.soundStreamSliders.clear();

      int groupCursor = 0;

      if (allStreams.empty()) {
        // d.soundEmptyLabel handles the empty state (positioned in build).
      } else {
        for (std::size_t gi = 0; gi < appGroups.size(); ++gi) {
          const auto& ag = appGroups[gi];
          const bool isSingle = ag.streamIndices.size() == 1;
          const float absY = rowY0 + static_cast<float>(groupCursor) * rowStride - d.soundAppsScrollY;

          const AudioNode* rep = allStreams[ag.streamIndices.front()].node;

          // Group view for collapse/expand state.
          d.soundGroups.push_back({});
          auto& gv = d.soundGroups.back();
          gv.busName = rep->name;
          gv.isSingle = isSingle;
          // Restore collapsed state if this group existed before rebuild.
          auto it = savedCollapsed.find(rep->name);
          gv.collapsed = (it != savedCollapsed.end()) ? it->second : true;

          if (isSingle) {
            // ---- Single-instance app: plain row card, no grouping wrapper ----
            const auto& s = *allStreams[ag.streamIndices.front()].node;
            const bool isRec = allStreams[0].isRecording;

            auto rowCard = ui::box({.fill = ColorSpec{.fixed = rgbHex(0x141416)},
                                     .border = ColorSpec{.fixed = rgbHex(0x2B2B2F)}, .borderWidth = 1.0F,
                                     .radius = 10.0F, .width = rowW - 24.0F, .height = rowH});
            rowCard->setPosition(rowX + 12.0F, absY);
            auto* rowCardPtr = static_cast<Box*>(d.soundStreamList->addChild(std::move(rowCard)));
            d.soundStreamRows.push_back(rowCardPtr);
            gv.headerCard = rowCardPtr;
            gv.instanceRows.push_back(rowCardPtr);

            // App icon.
            std::string iconPath;
            if (!s.iconName.empty()) {
              iconPath = instance.iconResolver.resolve(s.iconName, 24);
            }
            if (iconPath.empty()) {
              const auto& entries = desktopEntries();
              std::string appKey;
              if (!s.applicationBinary.empty()) {
                appKey = s.applicationBinary;
                std::ranges::transform(appKey, appKey.begin(), [](unsigned char c) { return std::tolower(c); });
              } else if (!s.applicationName.empty()) {
                appKey = s.applicationName;
                std::ranges::transform(appKey, appKey.begin(), [](unsigned char c) { return std::tolower(c); });
              }
              if (!appKey.empty()) {
                if (auto entry = app_identity::findDesktopEntry(appKey, entries); entry.has_value() && !entry->icon.empty()) {
                  iconPath = instance.iconResolver.resolve(entry->icon, 24);
                }
              }
            }
            if (iconPath.empty()) {
              auto iconGlyph = ui::glyph({.glyph = "apps", .glyphSize = 16.0F,
                                           .color = ColorSpec{.fixed = kNotchTextMuted}});
              iconGlyph->setPosition(14.0F, 9.0F);
              rowCardPtr->addChild(std::move(iconGlyph));
            } else {
              auto iconImg = ui::image({.fit = ImageFit::Cover, .radius = 6.0F,
                                        .width = 24.0F, .height = 24.0F});
              iconImg->setPosition(14.0F, 9.0F);
              iconImg->setSourceFile(renderer, iconPath, 24, true);
              rowCardPtr->addChild(std::move(iconImg));
            }

            // App name (bold, white, ellipsized).
            auto nameLbl = ui::label({.text = s.applicationName.empty() ? s.name : s.applicationName,
                                       .fontSize = 13.0F, .fontWeight = FontWeight::Bold,
                                       .color = ColorSpec{.fixed = kNotchText},
                                       .maxWidth = 220.0F, .maxLines = 1,
                                       .ellipsize = TextEllipsize::End});
            nameLbl->setPosition(50.0F, 14.0F);
            rowCardPtr->addChild(std::move(nameLbl));

            // Single stream slider: x = 620, y = 12, width = 180.
            auto slider = static_cast<Slider*>(rowCardPtr->addChild(ui::slider({
                .minValue = 0.0F, .maxValue = 1.0F, .step = 0.01F,
                .value = std::clamp(s.volume, 0.0f, 1.0f),
                .trackHeight = Style::sliderTrackHeight,
                .thumbSize = Style::sliderThumbSize,
                .controlHeight = Style::controlHeightSm,
                .width = 180.0F,
                .onValueChanged = [this, id = s.id, isRec](double value) {
                  if (m_audio != nullptr) {
                    if (isRec) m_audio->setSourceOutputVolume(id, static_cast<float>(value));
                    else m_audio->setProgramOutputVolume(id, static_cast<float>(value));
                  }
                },
                .configure = [](Slider& ctrl) {
                  ctrl.setFillColor(ColorSpec{.fixed = kNotchText});
                  ctrl.setTrackColor(scaleAlpha(ColorSpec{.fixed = kNotchText}, 0.30F));
                },
            })));
            slider->setPosition(620.0F, 12.0F);
            slider->setSize(180.0F, slider->height());
            slider->layout(renderer);
            d.soundStreamSliders.push_back(slider);
            gv.instanceSliders.push_back(slider);
            gv.masterSlider = slider; // single slider doubles as master

            // Single stream mute button.
            auto muteBtn = this->makeHoverButton(instance,
                s.muted ? (isRec ? "microphone-off" : "volume-off") : (isRec ? "microphone" : "volume"), nullptr,
                [this, id = s.id, muted = s.muted, isRec]() {
                  if (m_audio != nullptr) {
                    if (isRec) m_audio->setSourceOutputMuted(id, !muted);
                    else m_audio->setProgramOutputMuted(id, !muted);
                  }
                },
                32.0F, 16.0F);
            muteBtn->setPosition(908.0F, 6.0F);
            muteBtn->layout(renderer);
            rowCardPtr->addChild(std::move(muteBtn));

            // Integer volume readout.
            auto pctLbl = ui::label({.text = std::format("{:.0f}", s.volume * 100.0),
                                      .fontSize = 11.0F,
                                      .color = ColorSpec{.fixed = kNotchTextMuted},
                                      .minWidth = 36.0F});
            pctLbl->setTextAlign(TextAlign::End);
            pctLbl->measure(renderer);
            pctLbl->setPosition(860.0F, 14.0F);
            rowCardPtr->addChild(std::move(pctLbl));

            groupCursor += 1; // single row
          } else {
            // ---- Multi-instance app: container card with header + instances ----
            const float instH = 34.0F;
            const float instGap = 6.0F;
            const float headerBottomGap = 8.0F;
            float containerHeight = rowH;
            if (!gv.collapsed) {
              containerHeight = rowH + headerBottomGap +
                  static_cast<float>(ag.streamIndices.size()) * instH +
                  static_cast<float>(ag.streamIndices.size() - 1) * instGap;
            }
            auto container = ui::box({.fill = ColorSpec{.fixed = rgbHex(0x1A1A1D)},
                                       .border = ColorSpec{.fixed = rgbHex(0x2A2A2F)}, .borderWidth = 1.0F,
                                       .radius = 10.0F, .width = rowW - 24.0F, .height = containerHeight});
            container->setPosition(rowX + 12.0F, absY);
            auto* containerPtr = static_cast<Box*>(d.soundStreamList->addChild(std::move(container)));
            d.soundStreamRows.push_back(containerPtr);
            gv.containerCard = containerPtr;
            gv.headerCard = containerPtr;

            // ---- Group header card ----
            auto card = ui::box({.fill = ColorSpec{.fixed = rgbHex(0x141416)},
                                 .border = ColorSpec{.fixed = rgbHex(0x2B2B2F)}, .borderWidth = 1.0F,
                                 .radius = 10.0F, .width = rowW - 24.0F, .height = rowH});
            card->setPosition(0.0F, 0.0F);
            auto* cardPtr = static_cast<Box*>(containerPtr->addChild(std::move(card)));
            d.soundStreamRows.push_back(cardPtr);

            // Real app icon.
            std::string iconPath;
            if (!rep->iconName.empty()) {
              iconPath = instance.iconResolver.resolve(rep->iconName, 24);
            }
            if (iconPath.empty()) {
              const auto& entries = desktopEntries();
              std::string appKey;
              if (!rep->applicationBinary.empty()) {
                appKey = rep->applicationBinary;
                std::ranges::transform(appKey, appKey.begin(), [](unsigned char c) { return std::tolower(c); });
              } else if (!rep->applicationName.empty()) {
                appKey = rep->applicationName;
                std::ranges::transform(appKey, appKey.begin(), [](unsigned char c) { return std::tolower(c); });
              }
              if (!appKey.empty()) {
                if (auto entry = app_identity::findDesktopEntry(appKey, entries); entry.has_value() && !entry->icon.empty()) {
                  iconPath = instance.iconResolver.resolve(entry->icon, 24);
                }
              }
            }
            if (iconPath.empty()) {
              auto iconGlyph = ui::glyph({.glyph = "apps", .glyphSize = 16.0F,
                                           .color = ColorSpec{.fixed = kNotchTextMuted}});
              iconGlyph->setPosition(14.0F, 9.0F);
              cardPtr->addChild(std::move(iconGlyph));
            } else {
              auto iconImg = ui::image({.fit = ImageFit::Cover, .radius = 6.0F,
                                        .width = 24.0F, .height = 24.0F});
              iconImg->setPosition(14.0F, 9.0F);
              iconImg->setSourceFile(renderer, iconPath, 24, true);
              cardPtr->addChild(std::move(iconImg));
            }

            // App name (bold, white, ellipsized).
            auto nameLbl = ui::label({.text = rep->applicationName.empty() ? rep->name : rep->applicationName,
                                       .fontSize = 13.0F, .fontWeight = FontWeight::Bold,
                                       .color = ColorSpec{.fixed = kNotchText},
                                       .maxWidth = 220.0F, .maxLines = 1,
                                       .ellipsize = TextEllipsize::End});
            nameLbl->setPosition(50.0F, 14.0F);
            cardPtr->addChild(std::move(nameLbl));

            // Master mute button.
            bool anyMuted = true;
            for (auto idx : ag.streamIndices) {
              const auto& s = *allStreams[idx].node;
              if (!s.muted) { anyMuted = false; }
            }
            auto masterMuteBtn = this->makeHoverButton(instance,
                anyMuted ? "volume-off" : "volume", nullptr,
                [this, &ag, &allStreams]() {
                  if (m_audio == nullptr) return;
                  for (auto idx : ag.streamIndices) {
                    const auto& s = *allStreams[idx].node;
                    if (!allStreams[idx].isRecording) m_audio->setProgramOutputMuted(s.id, true);
                    else m_audio->setSourceOutputMuted(s.id, true);
                  }
                },
                32.0F, 16.0F);
            masterMuteBtn->setPosition(810.0F, 6.0F);
            masterMuteBtn->layout(renderer);
            gv.masterMuteBtn = static_cast<Button*>(masterMuteBtn.get());
            cardPtr->addChild(std::move(masterMuteBtn));

            // Master volume slider: x = 620, y = 12, width = 180.
            auto masterSlider = static_cast<Slider*>(cardPtr->addChild(ui::slider({
                .minValue = 0.0F, .maxValue = 1.0F, .step = 0.01F,
                .value = rep->volume,
                .trackHeight = Style::sliderTrackHeight,
                .thumbSize = Style::sliderThumbSize,
                .controlHeight = Style::controlHeightSm,
                .width = 180.0F,
                .onValueChanged = [this, &ag, &allStreams](double value) {
                  if (m_audio == nullptr) return;
                  for (auto idx : ag.streamIndices) {
                    const auto& s = *allStreams[idx].node;
                    if (!allStreams[idx].isRecording) m_audio->setProgramOutputVolume(s.id, static_cast<float>(value));
                    else m_audio->setSourceOutputVolume(s.id, static_cast<float>(value));
                  }
                },
                .configure = [](Slider& ctrl) {
                  ctrl.setFillColor(ColorSpec{.fixed = kNotchText});
                  ctrl.setTrackColor(scaleAlpha(ColorSpec{.fixed = kNotchText}, 0.30F));
                },
            })));
            masterSlider->setPosition(620.0F, 12.0F);
            masterSlider->setSize(180.0F, masterSlider->height());
            masterSlider->layout(renderer);
            d.soundStreamSliders.push_back(masterSlider);
            gv.masterSlider = masterSlider;

            auto* g = &gv;

            // ---- Per-instance rows (hidden when collapsed) ----
            int instIdx = 0;
            for (auto idx : ag.streamIndices) {
              const auto& s = *allStreams[idx].node;
              const bool isRec = allStreams[idx].isRecording;
              const float instRelY = rowH + headerBottomGap + instIdx * (instH + instGap);

              auto rowCard = ui::box({.fill = ColorSpec{.fixed = rgbHex(0x141416)},
                                       .border = ColorSpec{.fixed = rgbHex(0x2B2B2F)}, .borderWidth = 1.0F,
                                       .radius = 10.0F, .width = rowW - 24.0F, .height = instH});
              rowCard->setPosition(0.0F, instRelY);
              rowCard->setVisible(!g->collapsed);
              auto* rowCardPtr = static_cast<Box*>(containerPtr->addChild(std::move(rowCard)));
              d.soundStreamRows.push_back(rowCardPtr);
              g->instanceRows.push_back(rowCardPtr);

              // Instance name (smaller).
              auto instNameLbl = ui::label({.text = s.streamTitle.empty() ? s.name : s.streamTitle,
                                             .fontSize = 11.0F, .fontWeight = FontWeight::Medium,
                                             .color = ColorSpec{.fixed = kNotchTextMuted},
                                             .maxWidth = 220.0F, .maxLines = 1,
                                             .ellipsize = TextEllipsize::End});
              instNameLbl->setPosition(50.0F, 14.0F);
              rowCardPtr->addChild(std::move(instNameLbl));

              // Instance mute button.
              auto instMuteBtn = this->makeHoverButton(instance,
                  s.muted ? (isRec ? "microphone-off" : "volume-off") : (isRec ? "microphone" : "volume"), nullptr,
                  [this, id = s.id, muted = s.muted, isRec]() {
                    if (m_audio != nullptr) {
                      if (isRec) m_audio->setSourceOutputMuted(id, !muted);
                      else m_audio->setProgramOutputMuted(id, !muted);
                    }
                  },
                  32.0F, 16.0F);
              instMuteBtn->setPosition(880.0F, 6.0F);
              instMuteBtn->layout(renderer);
              rowCardPtr->addChild(std::move(instMuteBtn));

              // Instance slider.
              auto slider = static_cast<Slider*>(rowCardPtr->addChild(ui::slider({
                  .minValue = 0.0F, .maxValue = 1.0F, .step = 0.01F,
                  .value = std::clamp(s.volume, 0.0f, 1.0f),
                  .trackHeight = Style::sliderTrackHeight,
                  .thumbSize = Style::sliderThumbSize,
                  .controlHeight = Style::controlHeightSm,
                  .width = 180.0F,
                  .onValueChanged = [this, id = s.id, isRec](double value) {
                    if (m_audio != nullptr) {
                      if (isRec) m_audio->setSourceOutputVolume(id, static_cast<float>(value));
                      else m_audio->setProgramOutputVolume(id, static_cast<float>(value));
                    }
                  },
                  .configure = [](Slider& ctrl) {
                    ctrl.setFillColor(ColorSpec{.fixed = kNotchText});
                    ctrl.setTrackColor(scaleAlpha(ColorSpec{.fixed = kNotchText}, 0.30F));
                  },
              })));
              slider->setPosition(620.0F, 10.0F);
              slider->setSize(180.0F, slider->height());
              slider->layout(renderer);
              d.soundStreamSliders.push_back(slider);
              g->instanceSliders.push_back(slider);

              // Integer volume readout.
              auto pctLbl = ui::label({.text = std::format("{:.0f}", s.volume * 100.0),
                                        .fontSize = 11.0F,
                                        .color = ColorSpec{.fixed = kNotchTextMuted},
                                        .minWidth = 36.0F});
              pctLbl->setTextAlign(TextAlign::End);
              pctLbl->measure(renderer);
              pctLbl->setPosition(860.0F, 14.0F);
              rowCardPtr->addChild(std::move(pctLbl));
              instIdx++;
            }

            // Chevron toggle button at right of group header.
            Glyph* chevronGlyph = nullptr;
            auto chevronBtn = this->makeHoverButton(instance,
                g->collapsed ? "chevron-right" : "chevron-down", &chevronGlyph,
                [this, &d, gIdx = static_cast<std::size_t>(d.soundGroups.size() - 1)]() {
                  if (gIdx < d.soundGroups.size()) {
                    d.soundGroups[gIdx].collapsed = !d.soundGroups[gIdx].collapsed;
                    if (d.soundGroups[gIdx].chevronGlyph != nullptr) {
                      d.soundGroups[gIdx].chevronGlyph->setGlyph(
                          d.soundGroups[gIdx].collapsed ? "chevron-right" : "chevron-down");
                    }
                    d.soundStreamSnapshotHash = "0"; // force immediate re-render
                  }
                },
                32.0F, 16.0F);
            chevronBtn->setPosition(855.0F, 6.0F);
            chevronBtn->layout(renderer);
            cardPtr->addChild(std::move(chevronBtn));
            gv.chevronGlyph = chevronGlyph;

            groupCursor += static_cast<int>(1 + ag.streamIndices.size()); // header + instances
          }
        }
      }
    }

    // Refresh existing group content (volumes, mute states, collapsed state).
    std::size_t gi = 0;
    for (auto& ag : appGroups) {
      if (gi >= d.soundGroups.size()) break;
      auto& gv = d.soundGroups[gi];
      const auto& rep = *allStreams[ag.streamIndices.front()].node;

      // Update master volume slider.
      if (gv.masterSlider != nullptr && !gv.masterSlider->dragging()) {
        gv.masterSlider->setValue(rep.volume);
      }

      // Update instance sliders.
      for (std::size_t ii = 0; ii < ag.streamIndices.size() && ii < gv.instanceSliders.size(); ++ii) {
        const auto& s = *allStreams[ag.streamIndices[ii]].node;
        if (gv.instanceSliders[ii] != nullptr && !gv.instanceSliders[ii]->dragging()) {
          gv.instanceSliders[ii]->setValue(s.volume);
        }
      }
      gi++;
    }

    // Update instance row visibility based on collapsed state.
    // Single-instance apps are always visible (no grouping wrapper).
    for (auto& gv : d.soundGroups) {
      if (gv.isSingle) continue;
      for (auto* row : gv.instanceRows) {
        row->setVisible(!gv.collapsed);
      }
    }
  }

  // Tab 9 — Bluetooth Devices (2-card layout): refresh and render device lists.

  // Tab 9 — Bluetooth Devices (2-card layout): refresh and render device lists.
  // Also refresh when Bluetooth state/devices changed (e.g. after clicking Scan
  // on the Sound tab) so the UI reflects live discovery state.
  if (m_bluetooth != nullptr && (activeTab == 9 || d.needsBluetoothRefresh)) {
    Renderer& renderer = instance.surface->renderTarget().renderer();
    d.needsBluetoothRefresh = false;
    const auto& state = m_bluetooth->state();

    // Auto-start discovery when the Bluetooth tab opens so nearby (including
    // unpaired/untrusted) devices appear without the user having to click Scan.
    if (activeTab == 9 && d.m_bluetoothLastActiveTab != 9) {
      d.m_bluetoothScanRequested = true;
      d.m_bluetoothLastActiveTab = 9;
      d.btDevicesScrollY = 0.0F;
    }

    // If a scan is requested, ensure the adapter is powered on and BlueZ
    // discovery is actually running. Power-on is async, so keep the request
    // pending until Powered=true, then call StartDiscovery.
    if (d.m_bluetoothScanRequested) {
      if (!state.powered) {
        if (!d.m_bluetoothPowerOnPending) {
          m_bluetooth->setPowered(true);
          d.m_bluetoothPowerOnPending = true;
        }
      } else {
        m_bluetooth->startDiscovery();
        d.m_bluetoothScanRequested = false;
        d.m_bluetoothPowerOnPending = false;
      }
    }

    // Left card: custom power toggle visual state.
    if (d.btPowerTrack != nullptr && d.btPowerThumb != nullptr) {
      const bool powered = state.powered;
      d.btPowerTrack->setFill(ColorSpec{.fixed = powered ? rgbHex(0xFFFFFF) : rgbHex(0x222225)});
      d.btPowerThumb->setFill(ColorSpec{.fixed = powered ? rgbHex(0x000000) : rgbHex(0x8E8E93)});
      float thumbSize = 18.0F;
      float thumbX = powered ? (262.0F + 40.0F - thumbSize - 2.0F) : (262.0F + 2.0F);
      d.btPowerThumb->setPosition(thumbX, 15.0F);
    }

    // Right card: scanning status.
    if (d.btScanningStatus != nullptr) {
      d.btScanningStatus->setText(state.discovering ? "Scanning..." : "");
    }

    // Collect all devices (paired + unpaired + connected), using address as fallback for unnamed.
    std::vector<const BluetoothDeviceInfo*> allDevs;
    for (const auto& dev : m_bluetooth->devices()) {
      allDevs.push_back(&dev);
    }

    // Apply live search filter (by name or MAC address).
    std::vector<const BluetoothDeviceInfo*> filtered;
    for (auto* dev : allDevs) {
      const std::string name = dev->alias.empty() ? dev->address : dev->alias;
      if (d.btSearchText.empty() ||
          name.find(d.btSearchText) != std::string::npos ||
          dev->address.find(d.btSearchText) != std::string::npos) {
        filtered.push_back(dev);
      }
    }

    // Split into connected (left card) and unified paired+available (right card).
    // Paired devices always sort first, then available/discovered devices.
    std::vector<const BluetoothDeviceInfo*> connected;
    std::vector<const BluetoothDeviceInfo*> paired;
    std::vector<const BluetoothDeviceInfo*> available;
    for (auto* dev : filtered) {
      if (dev->connected) {
        connected.push_back(dev);
      } else if (dev->paired) {
        paired.push_back(dev);
      } else {
        available.push_back(dev);
      }
    }
    auto cmp = [](const BluetoothDeviceInfo* a, const BluetoothDeviceInfo* b) {
      return (a->alias.empty() ? a->address : a->alias)
             < (b->alias.empty() ? b->address : b->alias);
    };
    std::ranges::sort(connected, cmp);
    std::ranges::sort(paired, cmp);
    std::ranges::sort(available, cmp);

    // Live-search empty state: show "No matching devices" when a non-empty search
    // filter matches nothing, so it doesn't look like scanning found nothing.
    const bool searchActive = !d.btSearchText.empty();
    if (d.btNoMatchesLabel != nullptr) {
      d.btNoMatchesLabel->setPosition(20.0F, 6.0F);
      d.btNoMatchesLabel->setVisible(searchActive && !allDevs.empty() && filtered.empty());
    }

    // ---- Left Card: Connected Device Telemetry Rows ----
    if (d.btConnectedList != nullptr) {
      for (auto* row : d.btConnectedRows) {
        d.btConnectedList->removeChild(row);
      }
      d.btConnectedRows.clear();

      if (connected.empty()) {
        auto empty = static_cast<Label*>(d.btConnectedList->addChild(ui::label({
            .text = "No devices connected",
            .fontSize = 13.0F,
            .color = ColorSpec{.fixed = kNotchTextMuted}})));
        empty->setPosition(12.0F, -d.btConnectedScrollY + 50.0F);
      } else {
        const float rowW = 316.0F;
        const float rowH = 62.0F;
        const float rowX = 12.0F;
        float rowY = -d.btConnectedScrollY;
        for (auto* dev : connected) {
          if (rowY > 136.0F && rowY < -rowH) {
            rowY += rowH;
            continue;
          }
          auto row = ui::box({.fill = ColorSpec{.fixed = rgbHex(0x1A1A1D)},
                              .border = ColorSpec{.fixed = rgbHex(0x2B2B2F)}, .borderWidth = 1.0F,
                              .radius = 10.0F, .width = rowW, .height = rowH});
          row->setPosition(rowX, rowY);
          auto* rowPtr = static_cast<Box*>(d.btConnectedList->addChild(std::move(row)));
          d.btConnectedRows.push_back(rowPtr);

          // Device icon (x = 12, y = 12, 20px).
          auto icon = ui::glyph({.glyph = btDeviceGlyph(dev->kind),
                                  .glyphSize = 20.0F,
                                  .color = ColorSpec{.fixed = kNotchAccent}});
          icon->setPosition(rowX + 12.0F, rowY + 12.0F);
          rowPtr->addChild(std::move(icon));

          // Device name (x = 40, y = 10).
          auto nameLbl = ui::label({.text = dev->alias.empty() ? dev->address : dev->alias,
                                     .fontSize = 13.0F, .fontWeight = FontWeight::Bold,
                                     .color = ColorSpec{.fixed = kNotchText},
                                     .maxWidth = 178.0F, .maxLines = 1,
                                     .ellipsize = TextEllipsize::End});
          nameLbl->setPosition(rowX + 40.0F, rowY + 10.0F);
          rowPtr->addChild(std::move(nameLbl));

          // MAC Address & Profile Subtitle (x = 40, y = 28).
          std::string subText = dev->address;
          subText += " · Peripheral";
          auto subLbl = ui::label({.text = subText,
                                    .fontSize = 11.0F,
                                    .color = ColorSpec{.fixed = kNotchTextMuted}});
          subLbl->setPosition(rowX + 40.0F, rowY + 28.0F);
          rowPtr->addChild(std::move(subLbl));

          // Battery Badge (x = 40, y = 44).
          std::string battText;
          if (dev->hasBattery) {
            battText = "Battery: " + std::to_string(dev->batteryPercent) + "%";
          } else {
            battText = "Connected";
          }
          auto battLbl = ui::label({.text = battText,
                                     .fontSize = 11.0F,
                                     .color = ColorSpec{.fixed = dev->hasBattery ? rgbHex(0x34D399) : kNotchAccent}});
          battLbl->setPosition(rowX + 40.0F, rowY + 44.0F);
          rowPtr->addChild(std::move(battLbl));

          // Disconnect Pill (x = 232, y = 18, w = 72, h = 26).
          auto discPill = ui::box({.fill = ColorSpec{.fixed = rgbHex(0x222225)},
                                   .border = ColorSpec{.fixed = rgbHex(0x2B2B2F)}, .borderWidth = 1.0F,
                                   .radius = 8.0F, .width = 72.0F, .height = 26.0F});
          discPill->setPosition(rowX + 232.0F, rowY + 18.0F);
          auto* discPillPtr = static_cast<Box*>(rowPtr->addChild(std::move(discPill)));
          auto discLabel = static_cast<Label*>(discPillPtr->addChild(ui::label({.text = "Disconnect",
                                                                                   .fontSize = 11.0F,
                                                                                   .color = ColorSpec{.fixed = kNotchText}})));
          discLabel->setPosition((72.0F - discLabel->width()) * 0.5F, 7.0F);
          auto discBtn = this->makeHoverButton(instance, "plug-connected", nullptr,
              [this, path = dev->path]() {
                if (m_bluetooth != nullptr) m_bluetooth->disconnectDevice(path);
              },
              26.0F, 13.0F);
          discBtn->setPosition(rowX + 232.0F + (72.0F - 26.0F) * 0.5F, rowY + 18.0F + (26.0F - 13.0F) * 0.5F);
          discBtn->layout(renderer);
          rowPtr->addChild(std::move(discBtn));

          rowY += rowH;
        }
      }
    }

    // ---- Right Card: Unified Device List (scrolling with Paired/Available sections) ----
    if (d.btDevicesList != nullptr) {
      const float rowStride = 46.0F;
      const float viewportH = 140.0F;

      // Build ordered item list: section headers interspersed with devices.
      // Paired devices (Paired == true) come first, then available/unpaired
      // devices (Paired == false, including untrusted/untrusted).
      struct ListItem {
        bool isHeader;
        std::string sectionLabel;
        const BluetoothDeviceInfo* dev;
      };
      std::vector<ListItem> items;
      if (!paired.empty()) {
        items.push_back({true, "Paired devices", nullptr});
        for (auto* dev : paired) items.push_back({false, "", dev});
      }
      if (!available.empty()) {
        items.push_back({true, "Available devices", nullptr});
        for (auto* dev : available) items.push_back({false, "", dev});
      }

      const int itemCount = static_cast<int>(items.size());
      const float maxScrollY = std::max(0.0f,
          static_cast<float>(itemCount) * rowStride - viewportH);
      // Clamp scroll offset.
      if (d.btDevicesScrollY < 0.0F) d.btDevicesScrollY = 0.0F;
      if (d.btDevicesScrollY > maxScrollY) d.btDevicesScrollY = maxScrollY;
      float subPixelOffset = d.btDevicesScrollY;

      // Render items that fall within the viewport into the 3 fixed slots.
      float rowY = -subPixelOffset;
      int slotIdx = 0;

      for (int itemIdx = 0; itemIdx < itemCount && slotIdx < 3; ++itemIdx) {
        const auto& item = items[itemIdx];
        float itemBottom = rowY + rowStride;

        // Check if this item overlaps the viewport.
        if (itemBottom > 0.0F && rowY < viewportH) {
          auto* slot = d.btDeviceSlots[slotIdx];

          // Clear previous slot content.
          for (auto* child : d.btDeviceSlotContents[slotIdx]) {
            slot->removeChild(child);
          }
          d.btDeviceSlotContents[slotIdx].clear();

          slot->setPosition(20.0F, rowY);
          slot->setSize(560.0F, 40.0F);
          slot->setVisible(true);

          const float rowX = 20.0F;
          const float slotY = rowY;

          if (item.isHeader) {
            // Section header label.
            auto headerLbl = ui::label({.text = item.sectionLabel,
                                       .fontSize = 11.0F,
                                       .fontWeight = FontWeight::Medium,
                                       .color = ColorSpec{.fixed = kNotchTextMuted}});
            headerLbl->setPosition(rowX + 26.0F, slotY + 6.0F);
            slot->addChild(std::move(headerLbl));
            d.btDeviceSlotContents[slotIdx].push_back(static_cast<Node*>(slot->children().back().get()));
          } else {
            auto* dev = item.dev;
            const float rowH = 40.0F;

            // Device-type glyph (x = 32 within slot, centered vertically).
            const char* devGlyph = btDeviceGlyph(dev->kind);
            // Override with headphones glyph for audio headset devices.
            std::string devNameLower = dev->alias.empty() ? dev->address : dev->alias;
            std::ranges::transform(devNameLower, devNameLower.begin(),
                [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (devNameLower.find("soundcore") != std::string::npos ||
                devNameLower.find("buds") != std::string::npos ||
                devNameLower.find("headphone") != std::string::npos ||
                devNameLower.find("airpods") != std::string::npos ||
                devNameLower.find("audio") != std::string::npos) {
              devGlyph = "headphones";
            }
            auto icon = ui::glyph({.glyph = devGlyph,
                                    .glyphSize = 16.0F,
                                    .color = ColorSpec{.fixed = dev->paired ? kNotchText : kNotchTextMuted}});
            icon->setPosition(rowX + 12.0F, slotY + (rowH - 16.0F) * 0.5F);
            slot->addChild(std::move(icon));
            d.btDeviceSlotContents[slotIdx].push_back(static_cast<Node*>(slot->children().back().get()));

            // Name & MAC/Status (x = 46 within slot).
            std::string tag = dev->paired ? "Paired" : "Available";
            std::string statusText = tag + " · " + dev->address;
            auto nameLbl = ui::label({.text = dev->alias.empty() ? dev->address : dev->alias,
                                       .fontSize = 13.0F, .fontWeight = FontWeight::Bold,
                                       .color = ColorSpec{.fixed = kNotchText},
                                       .maxWidth = 344.0F, .maxLines = 1,
                                       .ellipsize = TextEllipsize::End});
            nameLbl->setPosition(rowX + 26.0F, slotY + 6.0F);
            slot->addChild(std::move(nameLbl));
            d.btDeviceSlotContents[slotIdx].push_back(static_cast<Node*>(slot->children().back().get()));
            auto statusLbl = ui::label({.text = statusText,
                                         .fontSize = 11.0F,
                                         .color = ColorSpec{.fixed = kNotchTextMuted}});
            statusLbl->setPosition(rowX + 26.0F, slotY + 22.0F);
            slot->addChild(std::move(statusLbl));
            d.btDeviceSlotContents[slotIdx].push_back(static_cast<Node*>(slot->children().back().get()));

            // Right Action Buttons (y = 7 within slot).
            std::string primaryLabel = dev->paired ? "Connect" : "Pair";
            auto primaryGlyph = dev->paired ? "plug-connected" : "plus";
            auto primaryBtn = this->makeHoverButton(instance, primaryGlyph, nullptr,
                [this, path = dev->path, paired = dev->paired]() {
                  if (m_bluetooth != nullptr) {
                    if (paired) m_bluetooth->connect(path);
                    else m_bluetooth->pair(path);
                  }
                },
                26.0F, 13.0F);
            primaryBtn->setPosition(rowX + 560.0F - 102.0F, slotY + (rowH - 13.0F) * 0.5F);
            primaryBtn->layout(renderer);
            slot->addChild(std::move(primaryBtn));
            d.btDeviceSlotContents[slotIdx].push_back(static_cast<Node*>(slot->children().back().get()));

            // Forget/Remove icon button for paired devices only.
            if (dev->paired) {
              auto forgetBtn = this->makeHoverButton(instance, "trash", nullptr,
                  [this, path = dev->path]() {
                    if (m_bluetooth != nullptr) m_bluetooth->forget(path);
                  },
                  26.0F, 13.0F);
              forgetBtn->setPosition(rowX + 560.0F - 34.0F, slotY + (rowH - 13.0F) * 0.5F);
              forgetBtn->layout(renderer);
              slot->addChild(std::move(forgetBtn));
              d.btDeviceSlotContents[slotIdx].push_back(static_cast<Node*>(slot->children().back().get()));
            }
          }

          rowY += rowStride;
          ++slotIdx;
        } else if (rowY >= viewportH) {
          // Past viewport, stop.
          break;
        } else {
          // Item is above viewport, skip but advance.
          rowY += rowStride;
        }
      }

      // Hide remaining slots.
      for (; slotIdx < 3; ++slotIdx) {
        d.btDeviceSlots[slotIdx]->setVisible(false);
      }

      d.btDevicesList->layout(renderer);
    }
  }

  // Column 4 (Home tab): Bluetooth device list with scroll + Connect/Disconnect.
  if (m_bluetooth != nullptr && d.bluetoothList != nullptr) {
    const auto& state = m_bluetooth->state();
    if (d.bluetoothHeader != nullptr) {
      d.bluetoothHeader->setText(state.powered ? "BLUETOOTH" : "BLUETOOTH");
    }
    if (d.bluetoothRefreshGlyph != nullptr) {
      d.bluetoothRefreshGlyph->setGlyph("refresh");
    }
    if (d.bluetoothSettingsGlyph != nullptr) {
      d.bluetoothSettingsGlyph->setGlyph(state.powered ? "settings" : "power");
    }

    // Sort devices: connected first, then paired, then discovered.
    std::vector<const BluetoothDeviceInfo*> sorted;
    for (const auto& dev : m_bluetooth->devices()) {
      sorted.push_back(&dev);
    }
    std::sort(sorted.begin(), sorted.end(),
              [](const BluetoothDeviceInfo* a, const BluetoothDeviceInfo* b) {
                int rankA = a->connected ? 0 : (a->paired ? 1 : 2);
                int rankB = b->connected ? 0 : (b->paired ? 1 : 2);
                return rankA < rankB;
              });

    // Clear previous rows.
    for (auto* row : d.homeBtDeviceRows) {
      d.bluetoothList->removeChild(row);
    }
    d.homeBtDeviceRows.clear();

    const float rowW = 128.0F;
    const float rowH = 28.0F;
    const float rowPitch = 34.0F;
    const int maxVisible = 4;

    bool anyDevices = false;
    int renderIndex = 0;
    for (auto* dev : sorted) {
      if (renderIndex < d.homeBtScrollIndex) {
        renderIndex++;
        continue;
      }
      if (renderIndex - d.homeBtScrollIndex >= maxVisible) break;

      anyDevices = true;
      const float rowY = static_cast<float>(renderIndex - d.homeBtScrollIndex) * rowPitch;

      // Row container keeps hover pill, pill, icon, name and input area together so they can
      // be removed as a unit when the list is rebuilt.
      auto rowContainer = ui::node({.x = 0.0F, .y = rowY, .width = rowW, .height = rowH,
                                    .participatesInLayout = false});
      auto* rc = rowContainer.get();

      // Hover fill (#222225), revealed only while the pointer is over the row.
      auto hover = ui::box({.fill = ColorSpec{.fixed = rgbHex(0x222225)},
                            .radius = 8.0F, .width = rowW, .height = rowH,
                            .visible = false});
      hover->setPosition(0.0F, 0.0F);
      auto* hoverPtr = static_cast<Box*>(rowContainer->addChild(std::move(hover)));

      // Device pill (#1C1C1F, 1px #2B2B2F border when connected).
      auto pill = ui::box({.fill = ColorSpec{.fixed = rgbHex(0x1C1C1F)},
                           .border = dev->connected ? ColorSpec{.fixed = rgbHex(0x2B2B2F)}
                                                    : ColorSpec{},
                           .borderWidth = dev->connected ? 1.0F : 0.0F,
                           .radius = 8.0F, .width = rowW, .height = rowH});
      pill->setPosition(0.0F, 0.0F);
      rowContainer->addChild(std::move(pill));

      // Device-type icon (mouse / headphones / earbuds / keyboard / bluetooth fallback).
      auto icon = ui::glyph({.glyph = btDeviceGlyph(dev->kind), .glyphSize = 14.0F,
                             .color = ColorSpec{.fixed = dev->connected ? rgbHex(0xA6B5FF)
                                                                          : kNotchTextMuted}});
      icon->setPosition(8.0F, 7.0F);
      rowContainer->addChild(std::move(icon));

      // Device name.
      std::string name = dev->alias.empty() ? dev->address : dev->alias;
      auto nameLbl = ui::label({.text = name, .fontSize = 12.0F,
                                .color = ColorSpec{.fixed = dev->connected ? kNotchText
                                                                           : rgbHex(0xD0D0D5)},
                                .maxWidth = 92.0F, .maxLines = 1, .ellipsize = TextEllipsize::End});
      nameLbl->setPosition(28.0F, 7.0F);
      rowContainer->addChild(std::move(nameLbl));

      // Connect/Disconnect on click; hover reveals the #222225 fill.
      auto area = ui::inputArea({.x = 0.0F, .y = 0.0F, .width = rowW, .height = rowH,
                                 .participatesInLayout = false,
                                 .onEnter = [hoverPtr](const InputArea::PointerData&) {
                                   if (hoverPtr != nullptr) hoverPtr->setVisible(true);
                                 },
                                 .onLeave = [hoverPtr]() {
                                   if (hoverPtr != nullptr) hoverPtr->setVisible(false);
                                 },
                                 .onClick = [this, devPath = dev->path, connected = dev->connected](
                                     const InputArea::PointerData&) {
                                   if (m_bluetooth == nullptr) return;
                                   if (connected) {
                                     m_bluetooth->disconnectDevice(devPath);
                                   } else {
                                     m_bluetooth->connect(devPath);
                                   }
                                 }});
      rowContainer->addChild(std::move(area));

      d.bluetoothList->addChild(std::move(rowContainer));
      d.homeBtDeviceRows.push_back(static_cast<Node*>(rc));
      renderIndex++;
    }

    if (d.bluetoothEmpty != nullptr) {
      d.bluetoothEmpty->setVisible(!anyDevices);
    }
  }

  // Tab 10 — System Performance: live metrics from SystemMonitorService.
  if (activeTab == 10 && m_sysmon != nullptr) {
    const auto& stats = m_sysmon->latest();
    if (d.sysCpuPct != nullptr) {
      d.sysCpuPct->setText(std::format("{:.0f}%", stats.cpuUsagePercent));
    }
    if (d.sysCpuBar != nullptr) {
      d.sysCpuBar->setProgress(static_cast<float>(stats.cpuUsagePercent / 100.0));
    }
    if (d.sysCpuTemp != nullptr && stats.cpuTempAvailable) {
      d.sysCpuTemp->setText(std::format("{:.0f} °C", stats.cpuTempC.value_or(0.0)));
    }
    if (d.sysCpuLoad != nullptr) {
      d.sysCpuLoad->setText(std::format("load: {:.2f}", stats.loadAvg1));
    }
    if (d.sysMemUsed != nullptr && d.sysMemTotal != nullptr) {
      const double usedGiB = static_cast<double>(stats.ramUsedMb) / 1024.0;
      const double totalGiB = static_cast<double>(stats.ramTotalMb) / 1024.0;
      d.sysMemUsed->setText(std::format("{:.1f} GiB", usedGiB));
      d.sysMemTotal->setText(std::format("/ {:.1f} GiB", totalGiB));
    }
    if (d.sysMemPct != nullptr) {
      d.sysMemPct->setText(std::format("{:.0f}%", stats.ramUsagePercent));
    }
    if (d.sysMemBar != nullptr) {
      d.sysMemBar->setProgress(static_cast<float>(stats.ramUsagePercent / 100.0));
    }
    if (d.sysGpuPct != nullptr && stats.gpuUsagePercent.has_value()) {
      d.sysGpuPct->setText(std::format("{:.0f}%", stats.gpuUsagePercent.value()));
    }
    if (d.sysGpuBar != nullptr && stats.gpuUsagePercent.has_value()) {
      d.sysGpuBar->setProgress(static_cast<float>(stats.gpuUsagePercent.value() / 100.0));
    }
    if (d.sysGpuTemp != nullptr && stats.gpuTempC.has_value()) {
      d.sysGpuTemp->setText(std::format("{:.0f} °C", stats.gpuTempC.value()));
    }
    if (d.sysDiskUsed != nullptr) {
      d.sysDiskUsed->setText(std::format("{:.0f} GB", static_cast<double>(stats.ramUsedMb) / 1024.0));
    }
    if (d.sysNetRx != nullptr) {
      d.sysNetRx->setText(std::format("RX: {:.0f} B/s", stats.netRxBytesPerSec));
    }
    if (d.sysNetTx != nullptr) {
      d.sysNetTx->setText(std::format("TX: {:.0f} B/s", stats.netTxBytesPerSec));
    }
  }
}

void Bar::layoutSoundGroups(BarInstance& instance, Renderer& renderer) {
  auto& d = instance.notchDashboard;
  if (d.soundStreamList == nullptr || d.soundGroups.empty()) {
    return;
  }

  const float rowY0 = 0.0F;
  const float rowStride = 52.0F;
  const float instH = 34.0F;
  const float rowX = 12.0F;
  const float rowW = 952.0F - 24.0F;
  const float rowH = 42.0F;

  float groupCursor = 0;
  for (auto& gv : d.soundGroups) {
    const float absY = rowY0 + groupCursor * rowStride - d.soundAppsScrollY;

    if (gv.isSingle) {
      // Single-instance app: position the card directly, no container.
      if (gv.headerCard != nullptr) {
        gv.headerCard->setPosition(rowX, absY);
        gv.headerCard->setSize(rowW, rowH);
      }
      groupCursor += 1; // single row
    } else {
      // Multi-instance app: position container card.
      float containerHeight = rowH;
      if (!gv.collapsed) {
        const float instH = 34.0F;
        const float instGap = 6.0F;
        const float headerBottomGap = 8.0F;
        containerHeight = rowH + headerBottomGap +
            static_cast<float>(gv.instanceRows.size()) * instH +
            static_cast<float>(gv.instanceRows.size() - 1) * instGap;
      }
      if (gv.headerCard != nullptr) {
        gv.headerCard->setPosition(rowX, absY);
        gv.headerCard->setSize(rowW, containerHeight);
      }
      groupCursor += static_cast<int>(1 + gv.instanceRows.size()); // header + instances
    }
  }
}

void Bar::buildNotchTabHome(BarInstance& instance) {
  auto& d = instance.notchDashboard;
  Node* t = d.tabs[0];
  const float colW1 = 225.0F;  // Clock & Weather
  const float colW2 = 315.0F;  // Mini Media Player
  const float colW3 = 260.0F;  // Audio & Brightness (wider for sliders)
  const float colW4 = 148.0F;  // Bluetooth (narrower sidebar card)
  const float colGap = 12.0F;
  const float cardH = kNotchContentH;

  auto transportClick = [this](const char* method) {
    if (m_mpris == nullptr) {
      return;
    }
    auto ap = m_mpris->activePlayer();
    if (!ap.has_value()) {
      return;
    }
    if (std::string(method) == "previous") {
      m_mpris->previous(ap->busName);
    } else if (std::string(method) == "playPause") {
      m_mpris->playPause(ap->busName);
    } else if (std::string(method) == "next") {
      m_mpris->next(ap->busName);
    }
  };

  // A card column: #141416 fill, hairline border, radius 16, padding, gap.
  auto cardColumn = [&](float w, float h, float pad, float gap, FlexAlign align,
                        FlexJustify justify) -> std::unique_ptr<Flex> {
    return ui::column({.align = align, .justify = justify, .gap = gap, .padding = pad,
                       .fill = ColorSpec{.fixed = kNotchCard}, .radius = 16.0F,
                       .border = ColorSpec{.fixed = kNotchHairline}, .borderWidth = 1.0F,
                       .width = w, .height = h});
  };

  auto row = ui::row({.align = FlexAlign::Start, .justify = FlexJustify::Start, .gap = colGap,
                      .width = kNotchContentW, .height = kNotchContentH});
  auto* rowPtr = static_cast<Flex*>(t->addChild(std::move(row)));
  d.notchHomeRow = rowPtr;

  // ---- Column 1: Clock & Weather (bottom-aligned, 16px padding) ----
  {
    auto c = cardColumn(colW1, cardH, 16.0F, 10.0F, FlexAlign::Start, FlexJustify::End);
    auto* cr = c.get();
    d.homeTime = static_cast<Label*>(cr->addChild(ui::label({.text = "11:21 AM", .fontSize = 36.0F,
                                                              .fontWeight = FontWeight::Bold,
                                                              .color = ColorSpec{.fixed = kNotchText}})));
    d.homeDate = static_cast<Label*>(cr->addChild(ui::label({.text = "Saturday, 28 November", .fontSize = 14.0F,
                                                             .color = ColorSpec{.fixed = kNotchTextMuted}})));
    auto weatherRow = ui::row({.align = FlexAlign::Center, .gap = 8.0F});
    auto* wr = weatherRow.get();
    d.homeWeatherGlyph = static_cast<Glyph*>(wr->addChild(ui::glyph({.glyph = "sun", .glyphSize = 26.0F,
                                                                     .color = ColorSpec{.fixed = kNotchText}})));
    d.homeWeatherTemp = static_cast<Label*>(wr->addChild(ui::label({.text = "26°", .fontSize = 15.0F,
                                                                     .fontWeight = FontWeight::Bold,
                                                                     .color = ColorSpec{.fixed = kNotchText}})));
    d.homeWeatherCondition = static_cast<Label*>(wr->addChild(ui::label({.text = "Mostly clear", .fontSize = 14.0F,
                                                                          .color = ColorSpec{.fixed = kNotchText}})));
    cr->addChild(std::move(weatherRow));
    d.homeWeatherHighLow = static_cast<Label*>(cr->addChild(ui::label({.text = "H 30°  L 22°", .fontSize = 12.0F,
                                                                        .color = ColorSpec{.fixed = kNotchTextMuted}})));
    d.homeWeatherLocation = static_cast<Label*>(cr->addChild(ui::label({.text = "Malang", .fontSize = 12.0F,
                                                                        .color = ColorSpec{.fixed = kNotchTextMuted}})));
    rowPtr->addChild(std::move(c));
  }

  // ---- Column 2: Mini Media Player (absolute centered layout, 315x204) ----
  {
    auto c = cardColumn(colW2, cardH, 0.0F, 0.0F, FlexAlign::Start, FlexJustify::Start);
    auto* cr = c.get();

    // Absolute content container filling the card; children are placed explicitly.
    auto mediaContent = ui::node({.x = 0.0F, .y = 0.0F, .width = colW2, .height = cardH,
                                  .participatesInLayout = false});
    auto* mc = mediaContent.get();

    // Top row: 76x76 album art at (16, 20); title/artist/album beside it.
    auto albumArt = ui::image({.fit = ImageFit::Cover, .radius = 12.0F, .width = 76.0F, .height = 76.0F});
    albumArt->setVisible(true);
    albumArt->setPosition(16.0F, 20.0F);
    d.homeAlbumArt = static_cast<Image*>(mc->addChild(std::move(albumArt)));

    d.homeMediaTitle = static_cast<Label*>(mc->addChild(ui::label({.text = "Track Title", .fontSize = 15.0F,
                                                                   .fontWeight = FontWeight::Bold,
                                                                   .color = ColorSpec{.fixed = kNotchText},
                                                                   .maxWidth = 195.0F, .maxLines = 1,
                                                                   .ellipsize = TextEllipsize::End})));
    d.homeMediaTitle->setPosition(104.0F, 26.0F);

    d.homeMediaArtist = static_cast<Label*>(mc->addChild(ui::label({.text = "Artist Name", .fontSize = 13.0F,
                                                                    .color = ColorSpec{.fixed = kNotchTextMuted},
                                                                    .maxWidth = 195.0F, .maxLines = 1,
                                                                    .ellipsize = TextEllipsize::End})));
    d.homeMediaArtist->setPosition(104.0F, 48.0F);

    d.homeMediaAlbum = static_cast<Label*>(mc->addChild(ui::label({.text = "", .fontSize = 12.0F,
                                                                   .color = ColorSpec{.fixed = kNotchTextMuted},
                                                                   .maxWidth = 195.0F, .maxLines = 1,
                                                                   .ellipsize = TextEllipsize::End,
                                                                   .visible = false})));
    d.homeMediaAlbum->setPosition(104.0F, 70.0F);

    // Middle transport row (y = 114): 34x34 hover pills at x = 88 / 141 / 194.
    auto btnPrev = this->makeHoverButton(instance, "player-track-prev", &d.homeMediaPrev,
                                         [transportClick] { transportClick("previous"); }, 34.0F, 24.0F);
    btnPrev->setPosition(88.0F, 114.0F);
    mc->addChild(std::move(btnPrev));
    auto btnPlay = this->makeHoverButton(instance, "player-pause", &d.homeMediaPlayPause,
                                         [transportClick] { transportClick("playPause"); }, 34.0F, 26.0F);
    btnPlay->setPosition(141.0F, 114.0F);
    mc->addChild(std::move(btnPlay));
    auto btnNext = this->makeHoverButton(instance, "player-track-next", &d.homeMediaNext,
                                         [transportClick] { transportClick("next"); }, 34.0F, 24.0F);
    btnNext->setPosition(194.0F, 114.0F);
    mc->addChild(std::move(btnNext));

    // Bottom volume row (y = 162): volume-2 glyph + slider + right-aligned pct.
    d.homeMediaVolIcon = static_cast<Glyph*>(mc->addChild(ui::glyph({.glyph = "volume-2", .glyphSize = 18.0F,
                                                                     .color = ColorSpec{.fixed = kNotchText}})));
    d.homeMediaVolIcon->setPosition(18.0F, 162.0F);

    d.homeMediaVolume = static_cast<Slider*>(mc->addChild(ui::slider({
        .minValue = 0.0F,
        .maxValue = 1.0F,
        .step = 0.01F,
        .value = 0.6F,
        .trackHeight = Style::sliderTrackHeight,
        .thumbSize = Style::sliderThumbSize,
        .controlHeight = Style::controlHeightSm,
        .onValueChanged = [this, &d](double value) {
          if (m_mpris != nullptr) {
            auto ap = m_mpris->activePlayer();
            if (ap.has_value()) {
              m_mpris->setVolume(ap->busName, value);
              return;
            }
          }
          if (m_audio != nullptr) {
            m_audio->setVolume(static_cast<float>(value));
          }
        },
        .onDragEnd = [this, &d] {
          if (m_mpris != nullptr) {
            auto ap = m_mpris->activePlayer();
            if (ap.has_value() && d.homeMediaVolume != nullptr) {
              m_mpris->setVolume(ap->busName, d.homeMediaVolume->value());
              return;
            }
          }
          if (m_audio != nullptr && d.homeMediaVolume != nullptr) {
            m_audio->setVolume(static_cast<float>(d.homeMediaVolume->value()));
          }
        },
    })));
    d.homeMediaVolume->setPosition(46.0F, 162.0F);
    d.homeMediaVolume->setSize(206.0F, Style::controlHeightSm);
    d.homeMediaVolume->setFillColor(ColorSpec{.fixed = kNotchText});

    d.homeMediaVolumePct = static_cast<Label*>(mc->addChild(ui::label({.text = "65%", .fontSize = 12.0F,
                                                                       .color = ColorSpec{.fixed = kNotchTextMuted}})));
    d.homeMediaVolumePct->setPosition(260.0F, 162.0F);

    // Idle group: shown when no MPRIS session is active ("Nothing Playing" / "Idle").
    // Added with participatesInLayout=false so Flex doesn't try to lay it out vertically;
    // children are positioned absolutely inside Column 2 (315x204 card).
    {
      auto idleGroup = ui::node({.x = 0.0F, .y = 0.0F, .width = colW2, .height = cardH,
                                 .participatesInLayout = false});
      auto* ig = idleGroup.get();
      d.homeIdleGlyph = static_cast<Glyph*>(ig->addChild(ui::glyph({.glyph = "disc", .glyphSize = 48.0F,
                                                                    .color = ColorSpec{.fixed = kNotchTextMuted}})));
      d.homeIdleGlyph->setPosition(46.0F, 76.0F);
      d.homeIdleTitle = static_cast<Label*>(ig->addChild(ui::label({.text = "Nothing Playing", .fontSize = 15.0F,
                                                                    .fontWeight = FontWeight::Bold,
                                                                    .color = ColorSpec{.fixed = kNotchText}})));
      d.homeIdleTitle->setPosition(112.0F, 78.0F);
      d.homeIdleSubtitle = static_cast<Label*>(ig->addChild(ui::label({.text = "Idle", .fontSize = 13.0F,
                                                                       .color = ColorSpec{.fixed = kNotchTextMuted}})));
      d.homeIdleSubtitle->setPosition(112.0F, 100.0F);
      d.homeIdleGroup = static_cast<Node*>(cr->addChild(std::move(idleGroup)));
      d.homeIdleGroup->setVisible(false);
    }

    cr->addChild(std::move(mediaContent));
    rowPtr->addChild(std::move(c));
  }

  // ---- Column 3: Audio & Brightness (two equal stacked cards) ----
  {
    auto c3 = ui::column({.gap = 12.0F, .width = colW3, .height = cardH});
    // Card 3a: Audio Output & Input (two rows: Speaker Output + Microphone Input).
    auto c3a = cardColumn(colW3, 128.0F, 12.0F, 10.0F, FlexAlign::Center, FlexJustify::Start);
    auto* c3ar = c3a.get();

    // Row 1: Speaker Output — mute toggle + volume slider + pct + dots-vertical button.
    {
      auto outputRow = ui::row({.align = FlexAlign::Center, .gap = 10.0F});
      auto* r = outputRow.get();

      auto muteBtn = this->makeHoverButton(instance, "volume", &d.homeVolumeMuteGlyph,
          [this]() {
            if (m_audio == nullptr) return;
            const bool muted = m_audio->defaultSink() != nullptr && m_audio->defaultSink()->muted;
            m_audio->setMuted(!muted);
          },
          20.0F, 20.0F);
      r->addChild(std::move(muteBtn));

      d.homeVolumeSlider = static_cast<Slider*>(r->addChild(ui::slider({
          .minValue = 0.0F, .maxValue = 1.0F, .step = 0.01F, .value = 0.65F,
          .trackHeight = Style::sliderTrackHeight, .thumbSize = Style::sliderThumbSize,
          .controlHeight = Style::controlHeight, .flexGrow = 1.0F,
          .onValueChanged = [this](double value) {
            if (m_audio != nullptr) m_audio->setVolume(static_cast<float>(value));
          },
          .onDragEnd = [] {},
      })));
      d.homeVolumeSlider->setFillColor(ColorSpec{.fixed = kNotchText});

      d.homeVolumePct = static_cast<Label*>(r->addChild(ui::label({.text = "65%", .fontSize = 12.0F,
                                                                     .color = ColorSpec{.fixed = kNotchTextMuted}})));

      auto sinkDotsBtn = this->makeHoverButton(instance, "dots-vertical", &d.homeSinkChevronGlyph,
          [this, &instance, &d]() { openNotchSinkDropdown(instance, d.homeSinkChevronGlyph); },
          26.0F, 16.0F);
      r->addChild(std::move(sinkDotsBtn));

      c3ar->addChild(std::move(outputRow));
    }

    // Row 2: Microphone Input — mute toggle + mic slider + pct + dots-vertical button.
    {
      auto micRow = ui::row({.align = FlexAlign::Center, .gap = 10.0F});
      auto* r = micRow.get();

      auto micMuteBtn = this->makeHoverButton(instance, "microphone", &d.homeMicMuteGlyph,
          [this]() {
            if (m_audio == nullptr) return;
            const bool muted = m_audio->defaultSource() != nullptr && m_audio->defaultSource()->muted;
            m_audio->setMicMuted(!muted);
          },
          20.0F, 20.0F);
      r->addChild(std::move(micMuteBtn));

      d.homeMicSlider = static_cast<Slider*>(r->addChild(ui::slider({
          .minValue = 0.0F, .maxValue = 1.0F, .step = 0.01F, .value = 0.65F,
          .trackHeight = Style::sliderTrackHeight, .thumbSize = Style::sliderThumbSize,
          .controlHeight = Style::controlHeight, .flexGrow = 1.0F,
          .onValueChanged = [this](double value) {
            if (m_audio != nullptr) {
              const auto* src = m_audio->defaultSource();
              if (src != nullptr) m_audio->setSourceVolume(src->id, static_cast<float>(value));
            }
          },
          .onDragEnd = [] {},
      })));
      d.homeMicSlider->setFillColor(ColorSpec{.fixed = kNotchText});

      d.homeMicPct = static_cast<Label*>(r->addChild(ui::label({.text = "65%", .fontSize = 12.0F,
                                                                   .color = ColorSpec{.fixed = kNotchTextMuted}})));

      auto sourceDotsBtn = this->makeHoverButton(instance, "dots-vertical", &d.homeSourceChevronGlyph,
          [this, &instance, &d]() { openNotchSourceDropdown(instance, d.homeSourceChevronGlyph); },
          26.0F, 16.0F);
      r->addChild(std::move(sourceDotsBtn));

      c3ar->addChild(std::move(micRow));
    }

    c3->addChild(std::move(c3a));
// Card 3b: brightness row — glyph, slider, and readout in one centered horizontal row.
    auto c3b = cardColumn(colW3, 64.0F, 12.0F, 10.0F, FlexAlign::Center, FlexJustify::Start);
    auto* c3br = c3b.get();
    auto brightRow = ui::row({.align = FlexAlign::Center, .gap = 10.0F, .height = 64.0F});
    auto* br = brightRow.get();
    d.homeBrightnessGlyph = static_cast<Glyph*>(br->addChild(ui::glyph({.glyph = "brightness", .glyphSize = 18.0F,
                                                                          .color = ColorSpec{.fixed = kNotchText}})));
    d.homeBrightnessSlider = static_cast<Slider*>(br->addChild(ui::slider({
        .minValue = 0.0F,
        .maxValue = 1.0F,
        .step = 0.01F,
        .value = 0.55F,
        .trackHeight = Style::sliderTrackHeight,
        .thumbSize = Style::sliderThumbSize,
        .controlHeight = Style::controlHeight,
        .flexGrow = 1.0F,
        .onValueChanged = [this](double value) {
          if (m_brightness != nullptr) {
            const auto& displays = m_brightness->displays();
            if (!displays.empty()) {
              m_brightness->setBrightness(displays.front().id, static_cast<float>(value));
            } else {
              m_brightness->setAllBrightness(static_cast<float>(value));
            }
          }
        },
        .onDragEnd = [] {},
    })));
    d.homeBrightnessSlider->setFillColor(ColorSpec{.fixed = kNotchText});
    d.homeBrightnessPct = static_cast<Label*>(br->addChild(ui::label({.text = "72%", .fontSize = 12.0F,
                                                                        .color = ColorSpec{.fixed = kNotchTextMuted}})));
    c3br->addChild(std::move(brightRow));
    c3->addChild(std::move(c3b));
    rowPtr->addChild(std::move(c3));
  }

  // ---- Column 4: Bluetooth ----
  {
    auto c = cardColumn(colW4, cardH, 0.0F, 0.0F, FlexAlign::Start, FlexJustify::Start);
    auto* cr = c.get();

    // Absolute content container filling the card; children are placed explicitly.
    auto btContent = ui::node({.x = 0.0F, .y = 0.0F, .width = colW4, .height = cardH,
                               .participatesInLayout = false});
    auto* bc = btContent.get();

    // Header row (y = 12, h = 26): "BLU..." label + centered refresh + settings icons.
    d.bluetoothHeader = static_cast<Label*>(bc->addChild(ui::label({.text = "BLUETOOTH", .fontSize = 11.0F,
                                                                     .fontWeight = FontWeight::Bold,
                                                                     .color = ColorSpec{.fixed = kNotchTextMuted},
                                                                     .maxWidth = 44.0F,
                                                                     .maxLines = 1,
                                                                     .ellipsize = TextEllipsize::End})));
    d.bluetoothHeader->setPosition(12.0F, 18.0F);

    auto btnRefresh = this->makeHoverButton(instance, "refresh", &d.bluetoothRefreshGlyph,
        [this]() {
          if (m_bluetooth == nullptr) return;
          if (m_bluetooth->state().discovering) {
            m_bluetooth->stopDiscovery();
          } else {
            m_bluetooth->startDiscovery();
          }
        },
        26.0F, 14.0F);
    btnRefresh->setPosition(84.0F, 12.0F);
    bc->addChild(std::move(btnRefresh));

    auto btnSettings = this->makeHoverButton(instance, "settings", &d.bluetoothSettingsGlyph,
        [this]() {
          if (m_bluetooth == nullptr) return;
          if (!m_bluetooth->state().powered) {
            m_bluetooth->setPowered(true);
          } else {
            kLog.info("bluetooth settings");
          }
        },
        26.0F, 14.0F);
    btnSettings->setPosition(112.0F, 12.0F);
    bc->addChild(std::move(btnSettings));

    // Device list container (y = 46): rows rendered at row * 34 inside it.
    d.bluetoothList = static_cast<Node*>(bc->addChild(ui::node({.x = 10.0F, .y = 46.0F,
                                                                .width = 128.0F, .height = 154.0F,
                                                                .participatesInLayout = false})));
    d.bluetoothEmpty = static_cast<Label*>(d.bluetoothList->addChild(ui::label({.text = "No paired devices",
                                                                                 .fontSize = 13.0F,
                                                                                 .color = ColorSpec{.fixed = kNotchTextMuted}})));
    d.bluetoothEmpty->setPosition(0.0F, 0.0F);

    cr->addChild(std::move(btContent));
    rowPtr->addChild(std::move(c));
  }
}


void Bar::openNotchSinkDropdown(BarInstance& instance, Node* anchorNode) {
  if (m_audio == nullptr || m_notchSinkPopup == nullptr || instance.surface == nullptr) {
    return;
  }
  wl_surface* surface = instance.surface->wlSurface();
  if (m_notchSinkPopup->isOpen()) {
    m_notchSinkPopup->close();
    PanelManager::instance().clearActivePopup();
    endAttachedPopup(surface);
    return;
  }
  auto* d = &instance.notchDashboard;
  Node* anchor = anchorNode != nullptr ? anchorNode : d->soundSinkChevronGlyph;
  if (anchor == nullptr) {
    return;
  }

  const auto& sinks = m_audio->state().sinks;
  const auto* cur = m_audio->defaultSink();
  std::vector<ContextMenuControlEntry> entries;
  entries.reserve(sinks.size());
  for (const auto& sink : sinks) {
    entries.push_back(ContextMenuControlEntry{
        .id = static_cast<std::int32_t>(sink.id),
        .label = audioDeviceLabel(sink),
        .checkmark = true,
        .toggleState = (cur != nullptr && sink.id == cur->id) ? 1 : 0,
    });
  }
  if (entries.empty()) {
    return;
  }

  float anchorX = 0.0F;
  float anchorY = 0.0F;
  Node::absolutePosition(anchor, anchorX, anchorY);

  beginAttachedPopup(surface);
  PanelManager::instance().setActivePopup(m_notchSinkPopup.get());

  m_notchSinkPopup->setOnActivate([this, surface](const ContextMenuControlEntry& entry) {
    if (m_audio == nullptr) {
      return;
    }
    m_audio->setDefaultSink(static_cast<std::uint32_t>(std::max<std::int32_t>(0, entry.id)));
    m_notchSinkPopup->close();
    PanelManager::instance().clearActivePopup();
    endAttachedPopup(surface);
  });

  m_notchSinkPopup->setOnDismissed([this, surface] {
    PanelManager::instance().clearActivePopup();
    endAttachedPopup(surface);
  });

  const float scale = static_cast<float>(instance.scale);
  m_notchSinkPopup->open(ContextMenuPopupRequest{
      .entries = std::move(entries),
      .minMenuWidth = 240.0F * scale,
      .maxMenuWidth = 420.0F * scale,
      .maxVisible = 10,
      .anchor = PopupAnchorRect{
          .x = static_cast<std::int32_t>(anchorX),
          .y = static_cast<std::int32_t>(anchorY),
          .width = 26,
          .height = 26,
      },
      .parent = PopupSurfaceParent{
          .attach = m_platform->layerShell().popupAttach(instance.surface->layerSurface()),
          .output = instance.output,
      },
      .pointerParentSurface = surface,
  });
  if (!m_notchSinkPopup->isOpen()) {
    PanelManager::instance().clearActivePopup();
    endAttachedPopup(surface);
    return;
  }
}

void Bar::openNotchSourceDropdown(BarInstance& instance, Node* anchorNode) {
  if (m_audio == nullptr || m_notchSourcePopup == nullptr || instance.surface == nullptr) {
    return;
  }
  wl_surface* surface = instance.surface->wlSurface();
  if (m_notchSourcePopup->isOpen()) {
    m_notchSourcePopup->close();
    PanelManager::instance().clearActivePopup();
    endAttachedPopup(surface);
    return;
  }
  auto* d = &instance.notchDashboard;
  Node* anchor = anchorNode != nullptr ? anchorNode : d->soundSinkChevronGlyph;
  if (anchor == nullptr) {
    return;
  }

  const auto& sources = m_audio->state().sources;
  const auto* cur = m_audio->defaultSource();
  std::vector<ContextMenuControlEntry> entries;
  entries.reserve(sources.size());
  for (const auto& source : sources) {
    entries.push_back(ContextMenuControlEntry{
        .id = static_cast<std::int32_t>(source.id),
        .label = audioDeviceLabel(source),
        .checkmark = true,
        .toggleState = (cur != nullptr && source.id == cur->id) ? 1 : 0,
    });
  }
  if (entries.empty()) {
    return;
  }

  float anchorX = 0.0F;
  float anchorY = 0.0F;
  Node::absolutePosition(anchor, anchorX, anchorY);

  beginAttachedPopup(surface);
  PanelManager::instance().setActivePopup(m_notchSourcePopup.get());

  m_notchSourcePopup->setOnActivate([this, surface](const ContextMenuControlEntry& entry) {
    if (m_audio == nullptr) {
      return;
    }
    m_audio->setDefaultSource(static_cast<std::uint32_t>(std::max<std::int32_t>(0, entry.id)));
    m_notchSourcePopup->close();
    PanelManager::instance().clearActivePopup();
    endAttachedPopup(surface);
  });

  m_notchSourcePopup->setOnDismissed([this, surface] {
    PanelManager::instance().clearActivePopup();
    endAttachedPopup(surface);
  });

  const float scale = static_cast<float>(instance.scale);
  m_notchSourcePopup->open(ContextMenuPopupRequest{
      .entries = std::move(entries),
      .minMenuWidth = 240.0F * scale,
      .maxMenuWidth = 420.0F * scale,
      .maxVisible = 10,
      .anchor = PopupAnchorRect{
          .x = static_cast<std::int32_t>(anchorX),
          .y = static_cast<std::int32_t>(anchorY),
          .width = 26,
          .height = 26,
      },
      .parent = PopupSurfaceParent{
          .attach = m_platform->layerShell().popupAttach(instance.surface->layerSurface()),
          .output = instance.output,
      },
      .pointerParentSurface = surface,
  });
  if (!m_notchSourcePopup->isOpen()) {
    PanelManager::instance().clearActivePopup();
    endAttachedPopup(surface);
    return;
  }
}

void Bar::animateNotchHoverPill(BarInstance& instance, Box* pill, bool hovered) {
  if (pill == nullptr) {
    return;
  }
  float from = instance.m_notchPillHover[pill]; // inserts 0.0F for a new pill
  float to = hovered ? 1.0F : 0.0F;
  if (from == to) {
    return;
  }
  instance.animations.cancelForOwner(pill);
  instance.animations.animate(
      from, to, 140.0F, Easing::EaseOutCubic,
      [inst = &instance, pill](float v) {
        inst->m_notchPillHover[pill] = v;
        pill->setVisible(v > 0.001F);
        pill->setFill(scaleAlpha(ColorSpec{.fixed = kNotchPill}, v));
      },
      {}, pill);
  if (instance.surface != nullptr) {
    instance.surface->requestRedraw();
  }
}

Glyph* Bar::notchHoverIcon(BarInstance& instance, Node* parent, float x, float y, float size,
                           const std::string& glyphName, Color color, std::function<void()> onClick,
                           Box** outPill, InputArea** outArea) {
  const float pad = 6.0F;
  const float pillSize = size + pad * 2.0F;
  auto pill = ui::box({.fill = scaleAlpha(ColorSpec{.fixed = kNotchPill}, 0.0F),
                       .radius = pillSize * 0.5F, .width = pillSize, .height = pillSize});
  pill->setPosition(x - pad, y - pad);
  pill->setVisible(false);
  auto* pillPtr = static_cast<Box*>(parent->addChild(std::move(pill)));
  if (outPill != nullptr) {
    *outPill = pillPtr;
  }
  auto g = ui::glyph({.glyph = glyphName, .glyphSize = size, .color = ColorSpec{.fixed = color}});
  auto* glyph = static_cast<Glyph*>(parent->addChild(std::move(g)));
  glyph->setPosition(x, y);
  auto area = ui::inputArea({.x = x, .y = y, .width = size, .height = size,
                             .onEnter = [this, inst = &instance, pillPtr](const InputArea::PointerData&) {
                               if (inst != nullptr) {
                                 this->animateNotchHoverPill(*inst, pillPtr, true);
                               }
                             },
                             .onLeave = [this, inst = &instance, pillPtr]() {
                               if (inst != nullptr) {
                                 this->animateNotchHoverPill(*inst, pillPtr, false);
                               }
                             },
                             .onClick = notchVoidClick(std::move(onClick))});
  auto* areaPtr = static_cast<InputArea*>(area.get());
  parent->addChild(std::move(area));
  if (outArea != nullptr) {
    *outArea = areaPtr;
  }
  return glyph;
}

std::unique_ptr<Flex> Bar::makeHoverButton(BarInstance& instance, const std::string& glyphName,
                                           Glyph** outGlyph, std::function<void()> onClick,
                                           float btn, float glyphSize,
                                           std::function<void(const InputArea::PointerData&)> onRightClick) {
  ui::FlexProps colProps;
  colProps.align = FlexAlign::Center;
  colProps.justify = FlexJustify::Center;
  colProps.width = btn;
  colProps.height = btn;
  auto col = ui::column(colProps);
  auto* colPtr = static_cast<Flex*>(col.get());
  auto pill = ui::box({.fill = scaleAlpha(ColorSpec{.fixed = kNotchPill}, 0.0F),
                       .radius = btn * 0.5F, .width = btn, .height = btn,
                       .participatesInLayout = false});
  pill->setPosition(0.0F, 0.0F);
  pill->setVisible(false);
  auto* pillPtr = static_cast<Box*>(colPtr->addChild(std::move(pill)));
  auto g = ui::glyph({.glyph = glyphName, .glyphSize = glyphSize, .color = ColorSpec{.fixed = kNotchText}});
  auto* glyph = g ? static_cast<Glyph*>(colPtr->addChild(std::move(g))) : nullptr;
  // Fallback to a visible placeholder if glyph not found
  if (!glyph) {
    auto fallback = ui::glyph({.glyph = "circle", .glyphSize = glyphSize, .color = ColorSpec{.fixed = kNotchText}});
    glyph = fallback ? static_cast<Glyph*>(colPtr->addChild(std::move(fallback))) : nullptr;
  }
  if (outGlyph != nullptr) {
    *outGlyph = glyph;
  }
  auto area = ui::inputArea({.x = 0.0F, .y = 0.0F, .width = btn, .height = btn,
                             .participatesInLayout = false,
                             .onEnter = [this, inst = &instance, pillPtr](const InputArea::PointerData&) {
                               if (inst != nullptr) {
                                 this->animateNotchHoverPill(*inst, pillPtr, true);
                               }
                             },
                             .onLeave = [this, inst = &instance, pillPtr]() {
                               if (inst != nullptr) {
                                 this->animateNotchHoverPill(*inst, pillPtr, false);
                               }
                             },
                             .onClick = [onClick = std::move(onClick),
                                         onRightClick = std::move(onRightClick)](
                                 const InputArea::PointerData& data) {
                               if (onRightClick && data.button == BTN_RIGHT) {
                                 onRightClick(data);
                               } else if (onClick) {
                                  onClick();
                                }
                              }});
  auto* areaPtr = static_cast<InputArea*>(area.get());
  if (onRightClick) {
    areaPtr->setAcceptedButtons(InputArea::buttonMask(BTN_LEFT) | InputArea::buttonMask(BTN_RIGHT));
  }
  colPtr->addChild(std::move(area));
  return col;
}

void Bar::buildNotchTabMusic(BarInstance& instance) {
  auto& d = instance.notchDashboard;
  Node* t = d.tabs[1];

  // Album Artwork (164x164, radius 14)
  auto musicArt = ui::image({.fit = ImageFit::Cover, .radius = 14.0F, .width = 164.0F, .height = 164.0F});
  musicArt->setPosition(16.0F, 16.0F);
  musicArt->setVisible(true);
  d.musicAlbumArt = static_cast<Image*>(t->addChild(std::move(musicArt)));

  // Track Title
  d.musicTitle = static_cast<Label*>(t->addChild(ui::label({.text = "Track Title", .fontSize = 18.0F,
                                                            .fontWeight = FontWeight::Bold,
                                                            .color = ColorSpec{.fixed = kNotchText},
                                                            .maxWidth = 460.0F, .maxLines = 1,
                                                            .ellipsize = TextEllipsize::End})));
  d.musicTitle->setPosition(200.0F, 16.0F);

  // Artist Name
  d.musicArtist = static_cast<Label*>(t->addChild(ui::label({.text = "Artist Name", .fontSize = 14.0F,
                                                              .color = ColorSpec{.fixed = kNotchTextMuted},
                                                              .maxWidth = 460.0F, .maxLines = 1,
                                                              .ellipsize = TextEllipsize::End})));
  d.musicArtist->setPosition(200.0F, 40.0F);

  // Album Name (hidden until updateNotchContent supplies real album/player info).
  d.musicAlbum = static_cast<Label*>(t->addChild(ui::label({.text = "", .fontSize = 12.0F,
                                                             .color = ColorSpec{.fixed = kNotchTextMuted},
                                                              .maxWidth = 460.0F, .maxLines = 1,
                                                              .ellipsize = TextEllipsize::End,
                                                              .visible = false})));
  d.musicAlbum->setPosition(200.0F, 58.0F);

  // Seek Slider & Timestamps
  d.musicSeek = static_cast<Slider*>(t->addChild(ui::slider({
      .minValue = 0.0F,
      .maxValue = 1.0F,
      .step = 0.01F,
      .value = 0.0F,
      .trackHeight = Style::sliderTrackHeight,
      .thumbSize = Style::sliderThumbSize,
      .controlHeight = Style::controlHeightSm,
      .width = 460.0F,
      .onDragEnd = [this, &d] {
        if (m_mpris == nullptr) return;
        auto ap = m_mpris->activePlayer();
        if (ap.has_value() && d.musicSeek != nullptr) {
          m_mpris->setPosition(ap->busName, static_cast<int64_t>(d.musicSeek->value() * 1e6));
        }
      },
  })));
  d.musicSeek->setPosition(200.0F, 78.0F);

  d.musicElapsed = static_cast<Label*>(t->addChild(ui::label({.text = "00:00", .fontSize = 11.0F,
                                                               .color = ColorSpec{.fixed = kNotchTextMuted}})));
  d.musicElapsed->setPosition(200.0F, 102.0F);

  d.musicRemaining = static_cast<Label*>(t->addChild(ui::label({.text = "-00:00", .fontSize = 11.0F,
                                                                 .color = ColorSpec{.fixed = kNotchTextMuted},
                                                                 .textAlign = TextAlign::End})));
  d.musicRemaining->setPosition(616.0F, 102.0F);
d.musicRemaining->setSize(44.0F, 14.0F);

  // Transport Controls at y=124 - manually position 5 buttons across 460px width
  auto transportClick = [this](const char* method) {
    if (m_mpris == nullptr) {
      return;
    }
    auto ap = m_mpris->activePlayer();
    if (!ap.has_value()) {
      return;
    }
    if (std::string(method) == "previous") {
      m_mpris->previous(ap->busName);
    } else if (std::string(method) == "playPause") {
      m_mpris->playPause(ap->busName);
    } else if (std::string(method) == "next") {
      m_mpris->next(ap->busName);
    } else if (std::string(method) == "shuffle") {
      // MPRIS doesn't have shuffle, but we can implement it if needed
    } else if (std::string(method) == "repeat") {
      // MPRIS doesn't have repeat, but we can implement it if needed
    }
  };
  auto tc = transportClick;  // local copy for lambda capture
  const float transportBtnY = 128.0F;
  const float transportBtnStartX = 276.0F;
  const float transportBtnSpacing = 68.0F; // tighter cluster: 276, 344, 412, 480, 548
  const std::array<const char*, 5> transportGlyphs = {"arrows-shuffle", "player-track-prev", "player-pause", "player-track-next", "repeat"};
  std::array<std::function<void()>, 5> transportActions = {
    [tc] { tc("shuffle"); },
    [tc] { tc("previous"); },
    [tc] { tc("playPause"); },
    [tc] { tc("next"); },
    [tc] { tc("repeat"); }
  };
  const std::array<float, 5> transportBtnSizes = {18.0F, 24.0F, 26.0F, 24.0F, 18.0F};
  for (std::size_t i = 0; i < 5; ++i) {
    const float btnX = transportBtnStartX + static_cast<float>(i) * transportBtnSpacing;
    auto btn = this->makeHoverButton(instance, transportGlyphs[i],
                                     (i == 2) ? &d.musicPlayPause : nullptr,
                                     transportActions[i], 34.0F, transportBtnSizes[i]);
    btn->setPosition(btnX, transportBtnY);
    // Store container refs so we can hide/show them in idle state.
    Flex* btnPtr = btn.get();
    switch (i) {
      case 0: d.musicTransportShuffle = btnPtr; break;
      case 1: d.musicTransportPrev = btnPtr; break;
      case 2: d.musicTransportPlayPause = btnPtr; break;
      case 3: d.musicTransportNext = btnPtr; break;
      case 4: d.musicTransportRepeat = btnPtr; break;
    }
    t->addChild(std::move(btn));
  }

  // Music Volume Row: glyph at x=200, slider at x=230 w=396, pct at x=634, y=172.
  d.musicVolumeMuteGlyph = static_cast<Glyph*>(t->addChild(ui::glyph({.glyph = "volume", .glyphSize = 18.0F,
                                                                       .color = ColorSpec{.fixed = kNotchText}})));
  d.musicVolumeMuteGlyph->setPosition(200.0F, 172.0F);
  t->addChild(ui::inputArea({.x = 200.0F, .y = 172.0F, .width = 20.0F, .height = 20.0F,
                             .participatesInLayout = false,
                             .onClick = [this](const InputArea::PointerData&) {
                               if (m_mpris != nullptr) {
                                 auto ap = m_mpris->activePlayer();
                                 if (ap.has_value()) {
                                   const double curVol = ap->volume;
                                   m_mpris->setVolume(ap->busName, curVol > 0.0 ? 0.0 : 1.0);
                                   return;
                                 }
                               }
                               if (m_audio != nullptr) {
                                 const bool muted = m_audio->defaultSink() != nullptr && m_audio->defaultSink()->muted;
                                 m_audio->setMuted(!muted);
                               }
                             }}));
  d.musicVolume = static_cast<Slider*>(t->addChild(ui::slider({
      .minValue = 0.0F,
      .maxValue = 1.0F,
      .step = 0.01F,
      .value = 0.6F,
      .trackHeight = Style::sliderTrackHeight,
      .thumbSize = Style::sliderThumbSize,
      .controlHeight = Style::controlHeightSm,
      .width = 396.0F,
      .onValueChanged = [this](double value) {
        if (m_mpris != nullptr) {
          auto ap = m_mpris->activePlayer();
          if (ap.has_value()) {
            m_mpris->setVolume(ap->busName, value);
            return;
          }
        }
        if (m_audio != nullptr) {
          m_audio->setVolume(static_cast<float>(value));
        }
      },
      .onDragEnd = [] {},
  })));
  d.musicVolume->setPosition(230.0F, 172.0F);
  d.musicVolume->setFillColor(ColorSpec{.fixed = kNotchText});

  d.musicVolumePct = static_cast<Label*>(t->addChild(ui::label({.text = "60%", .fontSize = 11.0F,
                                                                  .color = ColorSpec{.fixed = kNotchTextMuted}})));
  d.musicVolumePct->setPosition(634.0F, 172.0F);

  // Right lyrics card: x=684, y=10, w=282, h=184 (684+282=966, 18px right margin)
  auto lyricsCard = ui::box({.fill = ColorSpec{.fixed = kNotchCard}, .border = ColorSpec{.fixed = kNotchHairline},
                             .borderWidth = 1.0F, .radius = 16.0F, .width = 282.0F, .height = 184.0F});
  lyricsCard->setPosition(684.0F, 10.0F);
  d.musicLyricsCard = static_cast<Box*>(t->addChild(std::move(lyricsCard)));
  // Center the lyrics label manually (card is 282x184, label centered in it)
  d.musicLyrics = static_cast<Label*>(d.musicLyricsCard->addChild(ui::label({.text = "No synced lyrics",
                                                                             .fontSize = 13.0F,
                                                                             .color = ColorSpec{.fixed = kNotchTextMuted},
                                                                             .maxWidth = 262.0F,
                                                                             .maxLines = 8,
                                                                             .textAlign = TextAlign::Center})));
  d.musicLyrics->setVisible(true);
  d.musicLyrics->setPosition(10.0F, 70.0F);

  // Idle group: shown when no MPRIS session is active ("Nothing Playing" / "Idle").
  // Positioned at tab origin; children sit at absolute tab coords (disc 228,78 / title 292,80 / subtitle 292,102).
  {
    auto idleGroup = ui::node({.x = 0.0F, .y = 0.0F, .width = kNotchContentW, .height = kNotchContentH,
                               .participatesInLayout = false});
    auto* ig = idleGroup.get();
    d.musicIdleGlyph = static_cast<Glyph*>(ig->addChild(ui::glyph({.glyph = "disc", .glyphSize = 48.0F,
                                                                   .color = ColorSpec{.fixed = rgbHex(0x8E8E93)}})));
    d.musicIdleGlyph->setPosition(228.0F, 78.0F);
    d.musicIdleTitle = static_cast<Label*>(ig->addChild(ui::label({.text = "Nothing Playing", .fontSize = 16.0F,
                                                                   .fontWeight = FontWeight::Bold,
                                                                   .color = ColorSpec{.fixed = kNotchText}})));
    d.musicIdleTitle->setPosition(292.0F, 80.0F);
    d.musicIdleSubtitle = static_cast<Label*>(ig->addChild(ui::label({.text = "Idle", .fontSize = 13.0F,
                                                                      .color = ColorSpec{.fixed = kNotchTextMuted}})));
    d.musicIdleSubtitle->setPosition(292.0F, 102.0F);
    d.musicIdleGroup = static_cast<Node*>(t->addChild(std::move(idleGroup)));
    d.musicIdleGroup->setVisible(false);
  }
}

void Bar::buildNotchTabClipboard(BarInstance& instance) {
  auto& d = instance.notchDashboard;
  Node* t = d.tabs[2];

  // Embed Noctalia's native ClipboardPanel (search, list, thumbnails, copy/pin/
  // delete buttons, clear button, scrolling — all handled natively).
  if (m_clipboardPanel == nullptr && m_clipboard != nullptr && m_asyncTextures != nullptr) {
    m_clipboardPanel = std::make_unique<ClipboardPanel>(m_clipboard, m_config, m_asyncTextures);
    m_clipboardPanel->setNotchCompactMode(true);
    m_clipboardPanel->create();
    if (auto root = m_clipboardPanel->releaseRoot()) {
      root->setPosition(0.0F, 0.0F);
      auto* rootPtr = root.get();
      d.clipboardCards.push_back(rootPtr);
      t->addChild(std::move(root));
    }
  }

  // Size the panel root to fill the tab content area.
  if (!d.clipboardCards.empty()) {
    d.clipboardCards.front()->setSize(kNotchContentW, kNotchContentH);
    d.clipboardCards.front()->setPosition(0.0F, 0.0F);
  }
}

void Bar::buildNotchTabAlerts(BarInstance& instance) {
  auto& d = instance.notchDashboard;
  Node* t = d.tabs[3];

  // Header row: "N notifications" label + Clear all button.
  d.alertsUnread = static_cast<Label*>(t->addChild(ui::label({.text = "0 notifications",
                                                              .fontSize = 13.0F,
                                                              .color = ColorSpec{.fixed = kNotchTextMuted}})));
  d.alertsUnread->setPosition(16.0F, 10.0F);

  auto clearAllBox = ui::box({.fill = ColorSpec{.fixed = kNotchCard},
                              .border = ColorSpec{.fixed = kNotchHairline}, .borderWidth = 1.0F,
                              .radius = 10.0F, .width = 96.0F, .height = 32.0F});
  clearAllBox->setPosition(872.0F, 4.0F);
  auto* clearAllBoxPtr = static_cast<Box*>(t->addChild(std::move(clearAllBox)));

  // Hover pill (#222225, radius 10) added FIRST so it sits BEHIND the glyph and label.
  auto clearHoverPill = ui::box({.fill = ColorSpec{.fixed = kNotchPill},
                                 .radius = 10.0F, .width = 96.0F, .height = 32.0F,
                                 .visible = false});
  clearHoverPill->setPosition(0.0F, 0.0F);
  auto* clearHoverPtr = static_cast<Box*>(clearAllBoxPtr->addChild(std::move(clearHoverPill)));

  // Trash icon on the left side of the Clear all pill (on top of hover pill).
  auto clearIcon = ui::glyph({.glyph = "trash", .glyphSize = 14.0F,
                              .color = ColorSpec{.fixed = kNotchText}});
  clearIcon->setPosition(12.0F, 9.0F);
  clearAllBoxPtr->addChild(std::move(clearIcon));

  // "Clear all" label inside the pill (on top of hover pill).
  auto clearLabel = ui::label({.text = "Clear all", .fontSize = 13.0F,
                               .color = ColorSpec{.fixed = kNotchText}});
  clearLabel->setPosition(32.0F, 8.0F);
  clearAllBoxPtr->addChild(std::move(clearLabel));

  // Topmost InputArea hit-box covering the whole pill.
  auto clearArea = ui::inputArea({.x = 0.0F, .y = 0.0F, .width = 96.0F, .height = 32.0F,
                                  .onEnter = [clearHoverPtr](const InputArea::PointerData&) {
                                    clearHoverPtr->setVisible(true);
                                  },
                                  .onLeave = [clearHoverPtr]() { clearHoverPtr->setVisible(false); },
                                  .onClick = [this, &d](const InputArea::PointerData&) {
                                    if (m_notifications != nullptr) m_notifications->clearHistory();
                                    d.alertsCards.clear();
                                    d.notificationsSnapshotHash.clear();
                                  }});
  clearAllBoxPtr->addChild(std::move(clearArea));

  // Scrollable notification list container (below the header).
  d.alertsList = static_cast<Node*>(t->addChild(ui::node({.x = 0.0F, .y = 44.0F,
                                                           .width = kNotchContentW,
                                                           .height = kNotchContentH - 44.0F,
                                                           .clipChildren = true})));
}

void Bar::buildNotchTabShelf(BarInstance& instance) {
  auto& d = instance.notchDashboard;
  Node* t = d.tabs[4];

  // Top action pill bar (y=4, h=34): 6 action pills.
  struct ShelfPill {
    std::string glyph;
    std::string label;
    float x;
    float w;
    std::function<void()> onClick;
  };
  const std::array<ShelfPill, 6> pills = {{
    ShelfPill{"plus", "Add", 16.0F, 84.0F, [this, &instance]() { shelfAddFiles(instance); }},
    ShelfPill{"archive", "Zip", 108.0F, 76.0F, [this, &instance]() { shelfZip(instance); }},
    ShelfPill{"folder", "Unzip", 192.0F, 88.0F, [this, &instance]() { shelfUnzip(instance); }},
    ShelfPill{"photo", "Convert", 288.0F, 112.0F, [this, &instance]() { shelfConvert(instance); }},
    ShelfPill{"crop", "Capture", 408.0F, 98.0F, [this, &instance]() { shelfCapture(instance); }},
    ShelfPill{"trash", "Clear", 514.0F, 72.0F, [this, &instance]() { shelfClear(instance); }},
  }};

  for (const auto& pill : pills) {
    const bool isConvert = (pill.glyph == "photo");
    // Resolve pill index (0..5) so hover pills and button handles line up.
    std::size_t idx = 0;
    if (pill.glyph == "plus") idx = 0;
    else if (pill.glyph == "archive") idx = 1;
    else if (pill.glyph == "folder") idx = 2;
    else if (pill.glyph == "photo") idx = 3;
    else if (pill.glyph == "crop") idx = 4;
    else if (pill.glyph == "trash") idx = 5;

    // Card pill box (#141416, radius 10, 1px #2B2B2F border).
    auto pillBox = ui::box({.fill = ColorSpec{.fixed = kNotchCard},
                            .border = ColorSpec{.fixed = kNotchHairline}, .borderWidth = 1.0F,
                            .radius = 10.0F, .width = pill.w, .height = 34.0F});
    pillBox->setPosition(pill.x, 4.0F);
    auto* pillBoxPtr = static_cast<Box*>(t->addChild(std::move(pillBox)));

    // Animated hover pill (#222225, radius 10) sitting on top of the card fill.
    auto hoverPill = ui::box({.fill = ColorSpec{.fixed = kNotchPill},
                              .radius = 10.0F, .width = pill.w, .height = 34.0F,
                              .visible = false});
    hoverPill->setPosition(0.0F, 0.0F);
    auto* hoverPtr = static_cast<Box*>(pillBoxPtr->addChild(std::move(hoverPill)));
    d.shelfHoverPills[idx] = hoverPtr;

    // Left icon: 14px Tabler glyph at x = 12, y = 10 (always present, including Clear).
    auto pillGlyph = ui::glyph({.glyph = pill.glyph, .glyphSize = 14.0F,
                                .color = ColorSpec{.fixed = kNotchText}});
    pillGlyph->setPosition(12.0F, 10.0F);
    pillBoxPtr->addChild(std::move(pillGlyph));

    // Convert ▾: 12px chevron-down glyph on the right (x = 88, y = 11).
    if (isConvert) {
      auto chevronGlyph = ui::glyph({.glyph = "chevron-down", .glyphSize = 12.0F,
                                     .color = ColorSpec{.fixed = kNotchText}});
      chevronGlyph->setPosition(88.0F, 11.0F);
      pillBoxPtr->addChild(std::move(chevronGlyph));
    }

    // Label: 13px rgbHex(0xFFFFFF) at y = 9, vertically centered on the same midline.
    auto pillLabel = ui::label({.text = pill.label, .fontSize = 13.0F,
                                .color = ColorSpec{.fixed = kNotchText}});
    pillLabel->setPosition(32.0F, 9.0F);
    pillLabel->setVisible(true);
    pillBoxPtr->addChild(std::move(pillLabel));

    // Topmost InputArea hit-box covering the whole pill: hover animation + click.
    auto area = ui::inputArea({.x = 0.0F, .y = 0.0F, .width = pill.w, .height = 34.0F,
                               .onEnter = [this, inst = &instance, hoverPtr](const InputArea::PointerData&) {
                                 if (inst != nullptr) {
                                   animateNotchHoverPill(*inst, hoverPtr, true);
                                 }
                               },
                               .onLeave = [this, inst = &instance, hoverPtr]() {
                                 if (inst != nullptr) {
                                   animateNotchHoverPill(*inst, hoverPtr, false);
                                 }
                               },
                               .onClick = [cb = pill.onClick](const InputArea::PointerData&) {
                                 if (cb) {
                                   cb();
                                 }
                               }});
    pillBoxPtr->addChild(std::move(area));

    // Store handle so layoutNotchDashboard can call .layout() on the pill box.
    d.shelfPillButtons[idx] = pillBoxPtr;
  }

  // Scrollable staged-file grid container (y=46..204).
  d.shelfGrid = static_cast<Node*>(t->addChild(ui::node({.x = 16.0F, .y = 46.0F,
                                                          .width = kNotchContentW - 32.0F,
                                                          .height = kNotchContentH - 50.0F,
                                                          .clipChildren = true})));
}

void Bar::shelfScan() {
  m_shelfFiles.clear();
  if (!std::filesystem::exists(m_shelfDir)) {
    return;
  }
  for (const auto& entry : std::filesystem::directory_iterator(m_shelfDir)) {
    if (entry.is_regular_file()) {
      m_shelfFiles.push_back(entry.path().filename().string());
    }
  }
  std::sort(m_shelfFiles.begin(), m_shelfFiles.end());
  m_shelfSerial++;
}

void Bar::shelfAddFiles(BarInstance& instance) {
  auto& d = instance.notchDashboard;
  (void)d;
  wl_surface* surface = instance.surface != nullptr ? instance.surface->wlSurface() : nullptr;
  if (surface == nullptr) {
    return;
  }
  // Ensure the notch is on the Shelf tab and expanded while files are picked.
  setNotchActiveTab(instance, 4);
  animateNotchExpand(instance, true);
  beginAttachedPopup(surface);
  instance.notchPinned = true;

  // Also open the default file manager on the shelf dir so files can be dragged/copied in directly.
  // Prefer a real file manager binary (not xdg-open, which can spawn a terminal for directories).
  std::string shelfOpenCmd;
  std::error_code ec;
  if (std::filesystem::exists("/usr/bin/thunar", ec)) {
    shelfOpenCmd = "thunar '" + shellQuote(m_shelfDir.string()) + "' 2>/dev/null &";
  } else if (std::filesystem::exists("/usr/bin/nautilus", ec)) {
    shelfOpenCmd = "nautilus '" + shellQuote(m_shelfDir.string()) + "' 2>/dev/null &";
  } else if (std::filesystem::exists("/usr/bin/dolphin", ec)) {
    shelfOpenCmd = "dolphin '" + shellQuote(m_shelfDir.string()) + "' 2>/dev/null &";
  } else if (std::filesystem::exists("/usr/bin/nemo", ec)) {
    shelfOpenCmd = "nemo '" + shellQuote(m_shelfDir.string()) + "' 2>/dev/null &";
  } else if (std::filesystem::exists("/usr/bin/pcmanfm", ec)) {
    shelfOpenCmd = "pcmanfm '" + shellQuote(m_shelfDir.string()) + "' 2>/dev/null &";
  } else if (std::filesystem::exists("/usr/bin/caja", ec)) {
    shelfOpenCmd = "caja '" + shellQuote(m_shelfDir.string()) + "' 2>/dev/null &";
  } else {
    shelfOpenCmd = "xdg-open '" + shellQuote(m_shelfDir.string()) + "' 2>/dev/null &";
  }
  std::system(shelfOpenCmd.c_str());

// Extract all file:// URIs from a command's output (portal gdbus, wl-paste, etc.).
auto extractUris = [](const std::string& out) -> std::vector<std::string> {
  std::vector<std::string> uris;
  std::size_t pos = 0;
  const std::string prefix = "file://";
  while ((pos = out.find(prefix, pos)) != std::string::npos) {
    pos += prefix.size();
    std::size_t end = pos;
    while (end < out.size() && out[end] != '\'' && out[end] != '"' && out[end] != ','
           && out[end] != ')' && out[end] != ']' && out[end] != '}' && out[end] != ' '
           && out[end] != '\n' && out[end] != '\r' && out[end] != '\t') {
      ++end;
    }
    std::string uri = out.substr(pos, end - pos);
    while (!uri.empty() && (uri.back() == '\'' || uri.back() == '"' || uri.back() == ','
                            || uri.back() == ')' || uri.back() == ']' || uri.back() == '}'
                            || uri.back() == ' ' || uri.back() == '\n' || uri.back() == '\r'
                            || uri.back() == '\t')) {
      uri.pop_back();
    }
    if (!uri.empty()) {
      uris.push_back(uri);
    }
    pos = end;
  }
  return uris;
};

// Read newline-separated paths from a popen command (runs off the main UI thread).
auto runCommandLines = [](const char* cmd) -> std::vector<std::string> {
  std::vector<std::string> out;
  FILE* pipe = popen(cmd, "r");
  if (pipe == nullptr) {
    return out;
  }
  char buffer[4096];
  std::string result;
  while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
    result += buffer;
  }
  pclose(pipe);
  std::size_t start = 0;
  while (start < result.size()) {
    const std::size_t nl = result.find('\n', start);
    std::string line = (nl == std::string::npos) ? result.substr(start) : result.substr(start, nl - start);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) {
      line.pop_back();
    }
    if (!line.empty()) {
      out.push_back(std::move(line));
    }
    if (nl == std::string::npos) {
      break;
    }
    start = nl + 1;
  }
  return out;
};

std::weak_ptr<bool> guard = m_shelfAlive;
std::thread([this, guard, surface, runCommandLines, extractUris] {
    if (auto g = guard.lock(); !g) {
      return;
    }

    // 1. Launch an interactive file/folder chooser off the main UI thread when + Add is clicked.
    //    Prefer the XDG Desktop Portal FileChooser (works on Niri/Nautilus), then
    //    zenity / kdialog / tkinter fallbacks. Clipboard paste is only a fallback here.
    std::vector<std::string> paths;
    std::error_code ecPortal;
    {
      std::string portalOut;
      {
        FILE* pipe = popen(
            "gdbus call --session --dest org.freedesktop.portal.Desktop "
            "--object-path /org/freedesktop/portal/desktop "
            "--method org.freedesktop.portal.FileChooser.OpenFile '' "
            "'Add Files or Folders to Shelf' "
            "{'multiple': <true>, 'directory': <true>} 2>/dev/null",
            "r");
        if (pipe != nullptr) {
          char buffer[4096];
          while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
            portalOut += buffer;
          }
          pclose(pipe);
        }
      }
      auto portalUris = extractUris(portalOut);
      for (const auto& uri : portalUris) {
        if (uri.rfind("file://", 0) == 0) {
          paths.push_back(uri.substr(7));
        }
      }
    }
    if (paths.empty() && std::filesystem::exists("/usr/bin/zenity", ecPortal)) {
      paths = runCommandLines("zenity --file-selection --multiple --separator=\"\\n\" --title=\"Add to Shelf\" 2>/dev/null");
    }
    if (paths.empty() && std::filesystem::exists("/usr/bin/kdialog", ecPortal)) {
      paths = runCommandLines("kdialog --getopenfilename --multiple 2>/dev/null");
    }
    if (paths.empty()) {
      paths = runCommandLines(
          "python3 -c 'import tkinter as tk, tkinter.filedialog as fd; r=tk.Tk(); r.withdraw(); "
          "print(\"\\n\".join(fd.askopenfilenames()))' 2>/dev/null");
    }

    // 2. Fallback: paste file:// URIs already on the Wayland clipboard (Ctrl+C on a file in Nautilus/Files).
    if (paths.empty()) {
      std::string clipboardRaw;
      {
        auto clipboardLines = runCommandLines("wl-paste --type text/uri-list 2>/dev/null");
        for (const auto& line : clipboardLines) {
          if (!clipboardRaw.empty()) clipboardRaw += "\n";
          clipboardRaw += line;
        }
      }
      auto clipboardPaths = extractUris(clipboardRaw);
      paths = std::move(clipboardPaths);
    }

    // 3. Fallback: save the latest clipboard image into the shelf dir.
    if (paths.empty() && m_clipboard != nullptr) {
      const auto& history = m_clipboard->history();
      if (!history.empty()) {
        auto uri = m_clipboard->imageDataUri(0);
        if (uri.has_value() && !uri.value().empty()) {
          const auto& latest = history[0];
          if (!latest.data.empty()) {
            std::string ts = std::to_string(std::time(nullptr));
            std::string out = (m_shelfDir / ("clipboard_" + ts + ".png")).string();
            std::ofstream ofs(out, std::ios::binary);
            ofs.write(reinterpret_cast<const char*>(latest.data.data()),
                      static_cast<std::streamsize>(latest.data.size()));
          }
        }
      }
    }

    // Copy imported files/folders into the shelf staging dir (recursive, overwrite).
    std::error_code ecCopy;
    const std::filesystem::copy_options opts =
        std::filesystem::copy_options::recursive | std::filesystem::copy_options::overwrite_existing;
    for (const auto& path : paths) {
      std::filesystem::copy(path, m_shelfDir / std::filesystem::path(path).filename(), opts, ecCopy);
    }
    shelfScan();

    // Back on the main thread: unlock the notch and refresh the cards.
    DeferredCall::callLater([this, guard, surface] {
      if (auto g = guard.lock(); !g) {
        return;
      }
      if (auto* inst = instanceForSurface(surface); inst != nullptr) {
        inst->notchPinned = false;
        endAttachedPopup(surface);
        m_shelfRefreshNeeded = true;
        updateNotchShelf(*inst);
      }
    });
  }).detach();
}

void Bar::shelfZip(BarInstance& instance) {
  auto& d = instance.notchDashboard;
  std::vector<std::string> bases = d.shelfSelectedFiles.empty()
                                       ? m_shelfFiles
                                       : std::vector<std::string>(d.shelfSelectedFiles.begin(),
                                                                  d.shelfSelectedFiles.end());
  if (bases.empty()) {
    return;
  }
  std::string outName;
  if (bases.size() == 1) {
    outName = std::filesystem::path(bases[0]).stem().string() + ".zip";
  } else {
    outName = "Archive_" + std::to_string(std::time(nullptr)) + ".zip";
  }
  std::string out = (m_shelfDir / outName).string();
  std::string cmd = "cd " + m_shelfDir.string() + " && zip -r '" + shellQuote(out) + "' ";
  for (const auto& base : bases) {
    cmd += shellQuote(base) + " ";
  }
  cmd += "2>/dev/null";
  std::system(cmd.c_str());
  d.shelfSelectedFiles.clear();
  d.shelfSelectionSerial++;
  shelfScan();
  updateNotchShelf(instance);
}

void Bar::shelfUnzip(BarInstance& instance) {
  auto& d = instance.notchDashboard;
  std::vector<std::string> bases = d.shelfSelectedFiles.empty()
                                       ? m_shelfFiles
                                       : std::vector<std::string>(d.shelfSelectedFiles.begin(),
                                                                  d.shelfSelectedFiles.end());
  std::error_code ec;
  for (const auto& base : bases) {
    std::string ext = std::filesystem::path(base).extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return std::tolower(c); });
    if (ext != ".zip" && ext != ".tar" && ext != ".gz" && ext != ".bz2" && ext != ".xz" && ext != ".tgz") {
      continue;
    }
    std::string destDir = (m_shelfDir / (base + ".extracted")).string();
    std::filesystem::create_directories(destDir, ec);
    std::string cmd;
    if (ext == ".zip") {
      cmd = "cd " + m_shelfDir.string() + " && unzip -o '" + shellQuote(base) + "' -d '"
            + shellQuote(destDir) + "' 2>/dev/null";
    } else if (ext == ".tar.gz" || ext == ".tgz") {
      cmd = "cd " + m_shelfDir.string() + " && tar xzf '" + shellQuote(base) + "' -C '"
            + shellQuote(destDir) + "' 2>/dev/null";
    } else if (ext == ".tar.bz2") {
      cmd = "cd " + m_shelfDir.string() + " && tar xjf '" + shellQuote(base) + "' -C '"
            + shellQuote(destDir) + "' 2>/dev/null";
    } else if (ext == ".tar") {
      cmd = "cd " + m_shelfDir.string() + " && tar xf '" + shellQuote(base) + "' -C '"
            + shellQuote(destDir) + "' 2>/dev/null";
    } else {
      // .gz / .bz2 / .xz single-file streams: decompress alongside.
      cmd = "cd " + m_shelfDir.string() + " && ( case '" + base + "' in *.gz) gzip -d -k '"
            + base + "' ;; *.bz2) bzip2 -d -k '" + base + "' ;; *.xz) xz -d -k '" + base
            + "' ;; esac ) 2>/dev/null";
    }
    if (!cmd.empty()) {
      std::system(cmd.c_str());
    }
  }
  d.shelfSelectedFiles.clear();
  d.shelfSelectionSerial++;
  shelfScan();
  updateNotchShelf(instance);
}

void Bar::shelfConvert(BarInstance& instance) {
  auto& d = instance.notchDashboard;
  // Ensure the shelf dir is scanned so staged files are known.
  shelfScan();
  std::vector<std::string> bases = d.shelfSelectedFiles.empty()
                                       ? m_shelfFiles
                                       : std::vector<std::string>(d.shelfSelectedFiles.begin(),
                                                                  d.shelfSelectedFiles.end());
  BarInstance* inst = &instance;
  wl_surface* surface = instance.surface != nullptr ? instance.surface->wlSurface() : nullptr;
  if (surface == nullptr || m_notchConvertPopup == nullptr) {
    return;
  }
  setNotchActiveTab(*inst, 4);
  animateNotchExpand(*inst, true);
  beginAttachedPopup(surface);
  inst->notchPinned = true;
  PanelManager::instance().setActivePopup(m_notchConvertPopup.get());

  const std::vector<std::string> sel = bases;
  m_notchConvertPopup->setOnActivate([this, inst, surface, sel](const ContextMenuControlEntry& entry) {
    if (sel.empty()) {
      m_notchConvertPopup->close();
      PanelManager::instance().clearActivePopup();
      endAttachedPopup(surface);
      inst->notchPinned = false;
      return;
    }
    std::string fmt;
    switch (entry.id) {
      case 1: fmt = "png"; break;
      case 2: fmt = "jpg"; break;
      case 3: fmt = "webp"; break;
      case 4: fmt = "pdf"; break;
      default: return;
    }
    for (const auto& base : sel) {
      std::string inPath = (m_shelfDir / base).string();
      std::string outPath = (m_shelfDir / (std::filesystem::path(base).stem().string() + "." + fmt)).string();
      std::string cmd;
      if (fmt == "pdf") {
        cmd = "libreoffice --headless --convert-to pdf --outdir '" + m_shelfDir.string()
              + "' '" + shellQuote(base) + "' 2>/dev/null &";
      } else {
        cmd = "magick '" + shellQuote(inPath) + "' '" + shellQuote(outPath) + "' 2>/dev/null &";
      }
      std::system(cmd.c_str());
    }
    shelfScan();
    updateNotchShelf(*inst);
    m_notchConvertPopup->close();
    PanelManager::instance().clearActivePopup();
    endAttachedPopup(surface);
    inst->notchPinned = false;
  });

  m_notchConvertPopup->setOnDismissed([this, surface, inst] {
    PanelManager::instance().clearActivePopup();
    endAttachedPopup(surface);
    inst->notchPinned = false;
  });

  const float scale = static_cast<float>(instance.scale);
  // Anchor below the Convert ▾ pill (x=288, w=112, y=4, h=34 → y=38).
  m_notchConvertPopup->open(ContextMenuPopupRequest{
      .entries = {
          {.id = 1, .label = "Convert to PNG"},
          {.id = 2, .label = "Convert to JPG"},
          {.id = 3, .label = "Convert to WebP"},
          {.id = 4, .label = "Convert to PDF"},
      },
      .minMenuWidth = 220.0F * scale,
      .maxMenuWidth = 360.0F * scale,
      .maxVisible = 4,
      .anchor = PopupAnchorRect{.x = static_cast<std::int32_t>(288.0F),
                                .y = static_cast<std::int32_t>(38.0F),
                                .width = static_cast<std::int32_t>(112.0F),
                                .height = 0},
      .parent = PopupSurfaceParent{
          .attach = m_platform->layerShell().popupAttach(instance.surface->layerSurface()),
          .output = instance.output,
      },
      .pointerParentSurface = surface,
  });
  if (!m_notchConvertPopup->isOpen()) {
    PanelManager::instance().clearActivePopup();
    endAttachedPopup(surface);
    inst->notchPinned = false;
  }
}

void Bar::shelfCapture(BarInstance& instance) {
  auto& d = instance.notchDashboard;
  (void)d;
  wl_surface* surface = instance.surface != nullptr ? instance.surface->wlSurface() : nullptr;
  if (surface == nullptr) {
    return;
  }
  setNotchActiveTab(instance, 4);
  animateNotchExpand(instance, false);
  std::string ts = std::to_string(std::time(nullptr));
  std::string out = (m_shelfDir / ("Screenshot_" + ts + ".png")).string();
  std::string cmd = "grim -g \"$(slurp)\" '" + shellQuote(out) + "' 2>/dev/null";
  std::system(cmd.c_str());
  // Re-expand the notch briefly after the capture.
  DeferredCall::callLater([this, &instance] {
    animateNotchExpand(instance, true);
    updateNotchShelf(instance);
  });
}

void Bar::shelfClear(BarInstance& instance) {
  auto& d = instance.notchDashboard;
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(m_shelfDir)) {
    if (entry.is_regular_file()) {
      std::filesystem::remove(entry.path(), ec);
    }
  }
  d.shelfSelectedFiles.clear();
  d.shelfSelectionSerial++;
  shelfScan();
  updateNotchShelf(instance);
}

void Bar::updateNotchShelf(BarInstance& instance) {
  auto& d = instance.notchDashboard;
  if (d.shelfGrid == nullptr) {
    return;
  }

  const std::uint64_t serial = m_shelfSerial;
  if (serial == d.shelfLastSerial && d.shelfScrollIndex == d.shelfLastScrollIndex
      && d.shelfSelectionSerial == d.shelfLastSelectionSerial && !d.shelfCards.empty()) {
    return;
  }
  d.shelfLastSerial = serial;
  d.shelfLastScrollIndex = d.shelfScrollIndex;
  d.shelfLastSelectionSerial = d.shelfSelectionSerial;

  // Remove previously added shelf cards.
  for (auto* card : d.shelfCards) {
    d.shelfGrid->removeChild(card);
  }
  d.shelfCards.clear();

  // Remove any stale empty-state label when files are present.
  if (!m_shelfFiles.empty() && d.shelfEmptyLabel != nullptr) {
    d.tabs[4]->removeChild(d.shelfEmptyLabel);
    d.shelfEmptyLabel = nullptr;
  }

  // Clamp scroll index (show up to 7 cards at a time).
  if (d.shelfScrollIndex < 0) d.shelfScrollIndex = 0;
  const int maxScroll = std::max(0, static_cast<int>(m_shelfFiles.size()) - 7);
  if (d.shelfScrollIndex > maxScroll) d.shelfScrollIndex = maxScroll;

  // Show empty state.
  if (m_shelfFiles.empty()) {
    if (d.shelfEmptyLabel == nullptr) {
      auto emptyLabel = ui::label({.text = "Drop or add files to Shelf", .fontSize = 13.0F,
                                   .color = ColorSpec{.fixed = kNotchTextMuted}});
      emptyLabel->setPosition((kNotchContentW - 32.0F) * 0.5F - 80.0F,
                              (kNotchContentH - 50.0F) * 0.5F - 6.5F);
      d.shelfEmptyLabel = static_cast<Label*>(d.tabs[4]->addChild(std::move(emptyLabel)));
    }
    return;
  }

  Renderer& renderer = instance.surface->renderTarget().renderer();
  const float cardW = 122.0F;
  const float cardH = 148.0F;
  const float cardStep = 134.0F;
  const float previewX = 16.0F;
  const float previewY = 12.0F;
  const float previewW = 90.0F;
  const float previewH = 84.0F;
  const float badgeX = 76.0F;
  const float badgeY = 68.0F;

  int visibleRow = 0;
  for (std::size_t i = static_cast<size_t>(d.shelfScrollIndex);
       i < m_shelfFiles.size() && visibleRow < 7; ++i, ++visibleRow) {
    const std::string& fname = m_shelfFiles[i];
    const std::filesystem::path fpath = m_shelfDir / fname;

    const bool selected = d.shelfSelectedFiles.count(fname) > 0;
    auto card = ui::box({.fill = ColorSpec{.fixed = kNotchCard},
                         .border = selected ? ColorSpec{.fixed = kNotchAccent}
                                            : ColorSpec{.fixed = kNotchHairline},
                         .borderWidth = selected ? 2.0F : 1.0F,
                         .radius = 14.0F, .width = cardW, .height = cardH});
    card->setPosition(static_cast<float>(visibleRow) * cardStep, 0.0F);
    auto* cardPtr = static_cast<Box*>(d.shelfGrid->addChild(std::move(card)));
    d.shelfCards.push_back(cardPtr);

    // Selection checkmark badge (top-right corner) when the card is selected.
    if (selected) {
      auto checkPill = ui::box({.fill = ColorSpec{.fixed = kNotchPill},
                                .radius = 9.0F, .width = 18.0F, .height = 18.0F});
      checkPill->setPosition(cardW - 24.0F, 6.0F);
      cardPtr->addChild(std::move(checkPill));
      auto checkGlyph = ui::glyph({.glyph = "check", .glyphSize = 12.0F,
                                   .color = ColorSpec{.fixed = kNotchText}});
      checkGlyph->setPosition(cardW - 24.0F + (18.0F - 12.0F) * 0.5F,
                              6.0F + (18.0F - 12.0F) * 0.5F);
      cardPtr->addChild(std::move(checkGlyph));
    }

    // Hover pill (#222225) behind the card content.
    auto hover = ui::box({.fill = ColorSpec{.fixed = kNotchPill}, .radius = 14.0F,
                          .width = cardW, .height = cardH, .visible = false});
    hover->setPosition(0.0F, 0.0F);
    auto* hoverPtr = static_cast<Box*>(cardPtr->addChild(std::move(hover)));

    // Preview area: image thumbnail, or a document/archive glyph inside a #1C1C1F rounded card.
    std::string ext = fpath.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return std::tolower(c); });
    const bool isImage = (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".webp" || ext == ".gif");
    if (isImage) {
      auto thumb = ui::image({.fit = ImageFit::Cover, .radius = 8.0F,
                              .width = previewW, .height = previewH});
      thumb->setPosition(previewX, previewY);
      auto* thumbImage = static_cast<Image*>(cardPtr->addChild(std::move(thumb)));
      thumbImage->setSourceFileAsync(renderer, *m_asyncTextures, fpath.string(), 90);
    } else {
      auto previewCard = ui::box({.fill = ColorSpec{.fixed = rgbHex(0x1C1C1F)},
                                  .radius = 8.0F, .width = previewW, .height = previewH});
      previewCard->setPosition(previewX, previewY);
      cardPtr->addChild(std::move(previewCard));
      const std::string docGlyph = (ext == ".zip" || ext == ".tar" || ext == ".gz" || ext == ".bz2" || ext == ".xz")
                                       ? "archive"
                                       : "file-text";
      auto glyph = ui::glyph({.glyph = docGlyph, .glyphSize = 44.0F,
                              .color = ColorSpec{.fixed = kNotchText}});
      glyph->setPosition(previewX + (previewW - 44.0F) * 0.5F,
                         previewY + (previewH - 44.0F) * 0.5F);
      cardPtr->addChild(std::move(glyph));
    }

    // Quick-Look (search) badge: 22x22 circular #222225 at bottom-right of the preview.
    auto badge = ui::box({.fill = ColorSpec{.fixed = kNotchPill}, .radius = 11.0F,
                          .width = 22.0F, .height = 22.0F});
    badge->setPosition(badgeX, badgeY);
    cardPtr->addChild(std::move(badge));
    auto badgeIcon = ui::glyph({.glyph = "search", .glyphSize = 13.0F,
                                .color = ColorSpec{.fixed = kNotchText}});
    badgeIcon->setPosition(badgeX + (22.0F - 13.0F) * 0.5F,
                           badgeY + (22.0F - 13.0F) * 0.5F);
    cardPtr->addChild(std::move(badgeIcon));

    // Filename.
    auto nameLabel = ui::label({.text = fname, .fontSize = 12.0F,
                                .fontWeight = FontWeight::Bold,
                                .color = ColorSpec{.fixed = kNotchText},
                                .maxWidth = 102.0F, .maxLines = 1, .textAlign = TextAlign::Center,
                                .ellipsize = TextEllipsize::End});
    nameLabel->setPosition(10.0F, 104.0F);
    cardPtr->addChild(std::move(nameLabel));

    // File size.
    auto sizeLabel = ui::label({.text = formatFileSize(fpath), .fontSize = 11.0F,
                                .color = ColorSpec{.fixed = kNotchTextMuted},
                                .width = 102.0F, .textAlign = TextAlign::Center});
    sizeLabel->setPosition(10.0F, 122.0F);
    cardPtr->addChild(std::move(sizeLabel));

    // Click area: single-click toggles selection, double-click opens the file,
    // right-click opens the shelf context menu.
    auto area = ui::inputArea({.acceptedButtons = InputArea::buttonMask({BTN_LEFT, BTN_RIGHT}),
                               .x = 0.0F,
                               .y = 0.0F,
                               .width = cardW,
                               .height = cardH,
                               .onEnter = [hoverPtr](const InputArea::PointerData&) {
                                 hoverPtr->setVisible(true);
                               },
                               .onLeave = [hoverPtr]() { hoverPtr->setVisible(false); },
                               .onClick = [this, &instance, &d, surface = instance.surface->wlSurface(),
                                           fname, fpathStr = fpath.string()]
                                           (const InputArea::PointerData& data) {
                                 if (data.button == BTN_RIGHT) {
                                   openShelfContextMenu(surface, fpathStr);
                                   return;
                                 }
                                 const auto now = std::chrono::steady_clock::now();
                                 const bool isDouble = d.shelfPendingClickTime.has_value()
                                     && d.shelfPendingClickFile == fpathStr
                                     && std::chrono::duration_cast<std::chrono::milliseconds>(
                                            now - *d.shelfPendingClickTime).count() < 250;
                                 if (isDouble) {
                                   // Double-click: ensure selected, then open.
                                   d.shelfSelectedFiles.insert(fname);
                                   d.shelfSelectionSerial++;
                                   d.shelfPendingClickTime.reset();
                                   d.shelfDoubleClickTimer.stop();
                                   updateNotchShelf(instance);
                                   std::string cmd = "xdg-open '" + shellQuote(fpathStr) + "' &";
                                   std::system(cmd.c_str());
                                   return;
                                 }
                                 // Single-click: toggle selection.
                                 if (d.shelfSelectedFiles.count(fname) > 0) {
                                   d.shelfSelectedFiles.erase(fname);
                                 } else {
                                   d.shelfSelectedFiles.insert(fname);
                                 }
                                 d.shelfSelectionSerial++;
                                 d.shelfPendingClickFile = fpathStr;
                                 d.shelfPendingClickTime = now;
                                 d.shelfDoubleClickTimer.stop();
                                 d.shelfDoubleClickTimer.start(
                                     std::chrono::milliseconds(250),
                                     [inst = &instance, pendingFile = fpathStr] {
                                       auto& d2 = inst->notchDashboard;
                                       if (d2.shelfPendingClickTime
                                           && d2.shelfPendingClickFile == pendingFile) {
                                         d2.shelfPendingClickTime.reset();
                                       }
                                     });
                                 updateNotchShelf(instance);
                               }});
    cardPtr->addChild(std::move(area));
  }
}

void Bar::openShelfContextMenu(wl_surface* surface, const std::string& fpath) {
  BarInstance* instance = nullptr;
  for (auto& inst : m_instances) {
    if (inst != nullptr && inst->isNotchMode && inst->surface != nullptr) {
      instance = inst.get();
      break;
    }
  }
  if (instance == nullptr || m_notchSinkPopup == nullptr || surface == nullptr) {
    return;
  }

  float ax = 0.0F;
  float ay = 0.0F;
  // Anchor at the card that triggered the menu; find it by the hovered shelf input area.
  if (auto* hovered = instance->inputDispatcher.hoveredArea(); hovered != nullptr) {
    Node::absolutePosition(hovered, ax, ay);
  }

  beginAttachedPopup(surface);
  instance->notchPinned = true;
  PanelManager::instance().setActivePopup(m_notchSinkPopup.get());

  const std::string pathCopy = fpath;
  m_notchSinkPopup->setOnActivate([this, surface, pathCopy](const ContextMenuControlEntry& entry) {
    if (entry.id == 1) { // Open
      std::string cmd = "xdg-open '" + shellQuote(pathCopy) + "' &";
      std::system(cmd.c_str());
    } else if (entry.id == 2) { // Copy file (path to clipboard)
      std::string cmd = "printf '%s' '" + shellQuote(pathCopy) + "' | wl-copy 2>/dev/null &";
      std::system(cmd.c_str());
    } else if (entry.id == 3) { // Remove from Shelf (files or folders, recursive)
      std::error_code ec;
      std::filesystem::remove_all(pathCopy, ec);
      shelfScan();
    }
    m_notchSinkPopup->close();
    PanelManager::instance().clearActivePopup();
    endAttachedPopup(surface);
    if (auto* inst = instanceForSurface(surface); inst != nullptr) {
      inst->notchPinned = false;
      updateNotchShelf(*inst);
    }
  });

  m_notchSinkPopup->setOnDismissed([this, surface] {
    PanelManager::instance().clearActivePopup();
    endAttachedPopup(surface);
    if (auto* inst = instanceForSurface(surface); inst != nullptr) {
      inst->notchPinned = false;
      updateNotchShelf(*inst);
    }
  });

  const float scale = static_cast<float>(instance->scale);
  m_notchSinkPopup->open(ContextMenuPopupRequest{
      .entries = {
          {.id = 1, .label = "Open"},
          {.id = 2, .label = "Copy file"},
          {.id = 3, .label = "Remove from Shelf"},
      },
      .minMenuWidth = 220.0F * scale,
      .maxMenuWidth = 360.0F * scale,
      .maxVisible = 3,
      .anchor = PopupAnchorRect{.x = static_cast<int>(ax), .y = static_cast<int>(ay), .width = 0, .height = 0},
      .parent = PopupSurfaceParent{
          .attach = m_platform->layerShell().popupAttach(instance->surface->layerSurface()), .output = instance->output
      },
      .pointerParentSurface = surface,
  });
  if (!m_notchSinkPopup->isOpen()) {
    PanelManager::instance().clearActivePopup();
    endAttachedPopup(surface);
    if (auto* inst = instanceForSurface(surface); inst != nullptr) {
      inst->notchPinned = false;
    }
  }
}

void Bar::buildNotchTabNotes(BarInstance& instance) {
  auto& d = instance.notchDashboard;
  Node* t = d.tabs[5];
  if (t == nullptr) {
    return;
  }

  // Scale factor for DPI-aware sizing (must be defined before first use).
  const float scale = static_cast<float>(instance.scale);

  // Notes JSON path.
  std::filesystem::path notesJsonPath = m_shelfDir.parent_path() / "notes.json";

  // ---- Top quick-note input bar (#141416 pill, radius 10) ----
  d.notesInputPill = static_cast<Node*>(t->addChild(ui::box({.fill = ColorSpec{.fixed = kNotchCard},
                                                               .border = ColorSpec{.fixed = kNotchHairline},
                                                               .borderWidth = 1.0F,
                                                               .radius = 9.0F * scale,
                                                               .width = 952.0F, .height = 30.0F})));
  d.notesInputPill->setPosition(16.0F, 4.0F);

  auto input = ui::input({.placeholder = "Jot something down and press Enter...",
                          .fontSize = 12.0F,
                          .controlHeight = 24.0F,
                          .horizontalPadding = 12.0F,
                          .width = 924.0F});
  input->setPosition(16.0F + 12.0F, 4.0F + 2.0F);
  input->setSubmitOnEnter(true);
  input->setFrameVisible(false);
  input->setOnFocusGain([this, &d]() {
    if (d.notesInputPill != nullptr) {
      static_cast<Box*>(d.notesInputPill)->setBorder(ColorSpec{.fixed = rgbHex(0x5B9BFF)}, 1.5F);
    }
  });
  input->setOnFocusLoss([this, &d]() {
    if (d.notesInputPill != nullptr) {
      static_cast<Box*>(d.notesInputPill)->setBorder(ColorSpec{.fixed = kNotchHairline}, 1.0F);
    }
  });
  input->setOnSubmit([this, &d, notesJsonPath = std::string(notesJsonPath)](const std::string& text) {
    // Trim whitespace.
    std::string trimmed = text;
    while (!trimmed.empty() && (trimmed.back() == ' ' || trimmed.back() == '\t' || trimmed.back() == '\n'
                                || trimmed.back() == '\r')) {
      trimmed.pop_back();
    }
    while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) {
      trimmed.erase(trimmed.begin());
    }
    if (trimmed.empty()) {
      return;
    }

    // Create timestamp.
    auto now = std::chrono::system_clock::now();
    auto timeT = std::chrono::system_clock::to_time_t(now);
    std::tm tm = {};
    localtime_r(&timeT, &tm);
    char tsBuf[64];
    std::strftime(tsBuf, sizeof(tsBuf), "%d %b · %I:%M %p", &tm);
    std::string timestamp = tsBuf;

    // Load existing notes from notes.json.
    std::vector<std::pair<std::string, std::string>> notes;
    std::vector<bool> notesPinned;
    {
      std::ifstream ifs(notesJsonPath);
      if (ifs) {
        std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        std::size_t pos = 0;
        while ((pos = content.find("\"text\"", pos)) != std::string::npos) {
          std::size_t colon = content.find(':', pos);
          std::size_t q1 = content.find('"', colon + 1);
          std::size_t q2 = content.find('"', q1 + 1);
          if (q1 != std::string::npos && q2 != std::string::npos) {
            std::string noteText = content.substr(q1 + 1, q2 - q1 - 1);
            std::string noteTs;
            std::size_t tsPos = content.find("\"timestamp\"", q2);
            if (tsPos != std::string::npos) {
              std::size_t tcolon = content.find(':', tsPos);
              std::size_t tq1 = content.find('"', tcolon + 1);
              std::size_t tq2 = content.find('"', tq1 + 1);
              if (tq1 != std::string::npos && tq2 != std::string::npos) {
                noteTs = content.substr(tq1 + 1, tq2 - tq1 - 1);
              }
            }
            bool pinned = false;
            std::size_t pPos = content.find("\"pinned\"", q2);
            if (pPos != std::string::npos && pPos < content.find("\"text\"", q2 + 1)) {
              std::size_t pcolon = content.find(':', pPos);
              std::size_t pval = content.find_first_not_of(" \t\n\r", pcolon + 1);
              if (pval != std::string::npos && content[pval] == 't') {
                pinned = true;
              }
            }
            notes.emplace_back(std::move(noteText), std::move(noteTs));
            notesPinned.push_back(pinned);
          }
          pos = q2 + 1;
        }
      }
    }

    // Pinned notes first (stable), then newest-first.
    {
      std::vector<std::size_t> order(notes.size());
      std::iota(order.begin(), order.end(), std::size_t{0});
      std::stable_sort(order.begin(), order.end(),
                       [&](std::size_t a, std::size_t b) {
                         return notesPinned[a] && !notesPinned[b];
                       });
      std::vector<std::pair<std::string, std::string>> sortedNotes;
      std::vector<bool> sortedPinned;
      sortedNotes.reserve(notes.size());
      sortedPinned.reserve(notesPinned.size());
      for (std::size_t idx : order) {
        sortedNotes.push_back(std::move(notes[idx]));
        sortedPinned.push_back(notesPinned[idx]);
      }
      notes = std::move(sortedNotes);
      notesPinned = std::move(sortedPinned);
    }

    // Prepend new note (unpinned).
    notes.insert(notes.begin(), {trimmed, timestamp});
    notesPinned.insert(notesPinned.begin(), false);

    // Save back to notes.json.
    std::ofstream ofs(notesJsonPath);
    if (ofs) {
      ofs << "[\n";
      for (std::size_t i = 0; i < notes.size(); ++i) {
        ofs << "  {\"text\": \"" << notes[i].first << "\", \"timestamp\": \""
            << notes[i].second << "\", \"pinned\": " << (notesPinned[i] ? "true" : "false")
            << "}";
        if (i + 1 < notes.size()) {
          ofs << ",";
        }
        ofs << "\n";
      }
      ofs << "]\n";
    }

    // Clear input.
    d.notesQuickInput->setValue("");

    // Force re-render: update snapshot hash and notify grid immediately.
    d.notesSnapshotHash = "0";
    if (d.notesGrid != nullptr) {
      d.notesGrid->notifyDataChanged();
    }
  });
  d.notesQuickInput = static_cast<Input*>(t->addChild(std::move(input)));

  // ---- Notes list: VirtualGridView for smooth scrolling ----
  d.notesAdapter = new NotesListAdapter(
      scale,
      &d.notesEntries,
      &d.notesPinned,
      // onCopy
      [this, &d](std::size_t index) {
        if (m_clipboard != nullptr && index < d.notesEntries.size()) {
          m_clipboard->copyText(d.notesEntries[index].first);
        }
      },
      // onTrash
      [this, &d, notesJsonPath = std::string(notesJsonPath)](std::size_t index) {
        if (index < d.notesEntries.size()) {
          std::filesystem::path trashNotesPath = m_shelfDir.parent_path() / "notes.json";
          std::string slotText = d.notesEntries[index].first;
          std::vector<std::pair<std::string, std::string>> notes;
          {
            std::ifstream ifs(trashNotesPath);
            if (ifs) {
              std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
              std::size_t pos = 0;
              while ((pos = content.find("\"text\"", pos)) != std::string::npos) {
                std::size_t colon = content.find(':', pos);
                std::size_t q1 = content.find('"', colon + 1);
                std::size_t q2 = content.find('"', q1 + 1);
                if (q1 != std::string::npos && q2 != std::string::npos) {
                  std::string nt = content.substr(q1 + 1, q2 - q1 - 1);
                  std::string nts;
                  std::size_t tsPos = content.find("\"timestamp\"", q2);
                  if (tsPos != std::string::npos) {
                    std::size_t tcolon = content.find(':', tsPos);
                    std::size_t tq1 = content.find('"', tcolon + 1);
                    std::size_t tq2 = content.find('"', tq1 + 1);
                    if (tq1 != std::string::npos && tq2 != std::string::npos) {
                      nts = content.substr(tq1 + 1, tq2 - tq1 - 1);
                    }
                  }
                  if (nt != slotText) {
                    notes.emplace_back(std::move(nt), std::move(nts));
                  }
                }
                pos = q2 + 1;
              }
            }
          }
          std::ofstream ofs(trashNotesPath);
          if (ofs) {
            ofs << "[\n";
            for (std::size_t j = 0; j < notes.size(); ++j) {
              ofs << "  {\"text\": \"" << notes[j].first << "\", \"timestamp\": \"" << notes[j].second << "\"}";
              if (j + 1 < notes.size()) {
                ofs << ",";
              }
              ofs << "\n";
            }
            ofs << "]\n";
            d.notesSnapshotHash = "0";
            if (d.notesGrid != nullptr) {
              d.notesGrid->notifyDataChanged();
            }
          }
        }
      },
      // onToggle
      [this, &d](std::size_t index) {
        if (index < d.notesEntries.size()) {
          std::filesystem::path toggleNotesPath = m_shelfDir.parent_path() / "notes.json";
          std::string slotText = d.notesEntries[index].first;
          std::string slotTimestamp = d.notesEntries[index].second;
          std::vector<std::pair<std::string, std::string>> notes;
          std::vector<bool> notesPinned2;
          {
            std::ifstream ifs(toggleNotesPath);
            if (ifs) {
              std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
              std::size_t pos = 0;
              while ((pos = content.find("\"text\"", pos)) != std::string::npos) {
                std::size_t colon = content.find(':', pos);
                std::size_t q1 = content.find('"', colon + 1);
                std::size_t q2 = content.find('"', q1 + 1);
                if (q1 != std::string::npos && q2 != std::string::npos) {
                  std::string nt = content.substr(q1 + 1, q2 - q1 - 1);
                  std::string nts;
                  std::size_t tsPos = content.find("\"timestamp\"", q2);
                  if (tsPos != std::string::npos) {
                    std::size_t tcolon = content.find(':', tsPos);
                    std::size_t tq1 = content.find('"', tcolon + 1);
                    std::size_t tq2 = content.find('"', tq1 + 1);
                    if (tq1 != std::string::npos && tq2 != std::string::npos) {
                      nts = content.substr(tq1 + 1, tq2 - tq1 - 1);
                    }
                  }
                  bool np = false;
                  std::size_t pPos = content.find("\"pinned\"", q2);
                  if (pPos != std::string::npos && pPos < content.find("\"text\"", q2 + 1)) {
                    std::size_t pcolon = content.find(':', pPos);
                    std::size_t pval = content.find_first_not_of(" \t\n\r", pcolon + 1);
                    if (pval != std::string::npos && content[pval] == 't') {
                      np = true;
                    }
                  }
                  notes.emplace_back(std::move(nt), std::move(nts));
                  notesPinned2.push_back(np);
                }
                pos = q2 + 1;
              }
            }
          }
          // Toggle this note's pinned state by matching text+timestamp.
          for (std::size_t j = 0; j < d.notesEntries.size(); ++j) {
            if (d.notesEntries[j].first == slotText && d.notesEntries[j].second == slotTimestamp) {
              if (j < notesPinned2.size()) {
                notesPinned2[j] = !notesPinned2[j];
              }
              break;
            }
          }
          std::ofstream ofs(toggleNotesPath);
          if (ofs) {
            ofs << "[\n";
            for (std::size_t j = 0; j < notes.size(); ++j) {
              ofs << "  {\"text\": \"" << notes[j].first << "\", \"timestamp\": \"" << notes[j].second << "\"}";
              if (j + 1 < notes.size()) {
                ofs << ",";
              }
              ofs << "\n";
            }
            ofs << "]\n";
            d.notesSnapshotHash = "0";
            if (d.notesGrid != nullptr) {
              d.notesGrid->notifyDataChanged();
            }
          }
        }
      },
      // onExpand: expand note to full text when truncated.
      [this, &d](std::size_t index) {
        if (index < d.notesEntries.size()) {
          d.notesExpanded.insert(index);
          d.notesSnapshotHash = "0";
          if (d.notesGrid != nullptr) {
            d.notesGrid->notifyDataChanged();
          }
        }
      },
      &d.notesExpanded
  );

  // Notes list container (Flex) at y=44, height=112 (~4 compact rows).
  auto notesListFlex = ui::column({
      .align = FlexAlign::Stretch,
      .gap = 0.0F,
      .clipChildren = true,
      .width = 924.0F,
      .height = 112.0F,
  });
  d.notesListContainer = notesListFlex.get();
  d.notesListContainer->setPosition(16.0F, 44.0F);
  d.notesListContainer->setSize(952.0F, 120.0F);
  t->addChild(std::move(notesListFlex));

  // VirtualGridView inside the flex container.
  d.notesGrid = static_cast<VirtualGridView*>(d.notesListContainer->addChild(
      ui::virtualGridView({
          .out = &d.notesGrid,
          .state = nullptr,
          .contentScale = scale,
          .columns = 1,
          .minCellWidth = std::nullopt,
          .cellHeight = kNotesRowHeight,
          .squareCells = false,
          .columnGap = 0.0F,
          .rowGap = 5.0F * scale,
          .overscanRows = kNotesOverscanRows,
          .itemCursorShape = WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER,
          .scrollbarVisible = false,
          .scrollCardStyleScale = std::nullopt,
          .adapter = d.notesAdapter,
          .width = 952.0F,
          .height = 120.0F,
          .flexGrow = 1.0F,
      })
  ));

  // Empty state label (overlay on top of the list container).
  auto emptyLbl = ui::label({.text = "No notes yet. Jot something down above.",
                             .color = ColorSpec{.fixed = kNotchTextMuted},
                             .width = 952.0F,
                             .textAlign = TextAlign::Center});
  emptyLbl->setFontSize(Style::fontSizeCaption * scale);
  emptyLbl->setPosition(16.0F, 100.0F);
  emptyLbl->setVisible(false);
  emptyLbl->setParticipatesInLayout(false);
  d.notesEmptyLabel = static_cast<Label*>(t->addChild(std::move(emptyLbl)));
}

// ===========================================================================
// Tab 6 — Calendar
// ===========================================================================
void Bar::buildNotchTabCalendar(BarInstance& instance) {
  auto& d = instance.notchDashboard;
  Node* t = d.tabs[6];
  const float scale = static_cast<float>(instance.scale);
  auto now = std::chrono::system_clock::now();
  std::time_t nowTime = std::chrono::system_clock::to_time_t(now);
  std::tm tm = *std::localtime(&nowTime);
  d.calYear = tm.tm_year + 1900;
  d.calMonth = tm.tm_mon + 1;
  d.calSelectedDay = tm.tm_mday;

  // Day grid container: create early so navigation buttons sit on top.
  d.calGrid = static_cast<Node*>(t->addChild(ui::node({.x = 16.0F, .y = 6.0F,
                                                       .width = 340.0F, .height = 192.0F})));

  // Left card: monthly calendar grid.
  auto leftCard = ui::box({.fill = ColorSpec{.fixed = kNotchCard},
                           .border = ColorSpec{.fixed = kNotchHairline}, .borderWidth = 1.0F,
                           .radius = 14.0F, .width = 340.0F, .height = 192.0F});
  leftCard->setPosition(16.0F, 6.0F);
  t->addChild(std::move(leftCard));

  // Month navigation row: <  Month YYYY  >
  {
    auto btn = this->makeHoverButton(instance, "chevron-left", nullptr,
                                     [this, &d, &instance]() {
                                       if (--d.calMonth < 1) {
                                         d.calMonth = 12;
                                         --d.calYear;
                                       }
                                       rebuildNotchTabCalendarDayGrid(instance);
                                       d.calRemindersSnapshotHash = "0";
                                     },
                                     26.0F, 22.0F);
    d.calPrevBtn = btn.get();
    d.calPrevBtn->setPosition(24.0F, 10.0F);
    t->addChild(std::move(btn));
  }

  d.calMonthLabel = static_cast<Label*>(t->addChild(ui::label({.text = "", .fontSize = 13.0F,
                                                                .color = ColorSpec{.fixed = kNotchText}})));
  d.calMonthLabel->setPosition(54.0F, 15.0F);

  {
    auto btn = this->makeHoverButton(instance, "chevron-right", nullptr,
                                     [this, &d, &instance]() {
                                       if (++d.calMonth > 12) {
                                         d.calMonth = 1;
                                         ++d.calYear;
                                       }
                                       rebuildNotchTabCalendarDayGrid(instance);
                                       d.calRemindersSnapshotHash = "0";
                                     },
                                     26.0F, 22.0F);
    d.calNextBtn = btn.get();
    d.calNextBtn->setPosition(308.0F, 10.0F);
    t->addChild(std::move(btn));
  }

  // Day header row Sun..Sat, centered across 340px card: colWidth=44, startX=32 (16px padding each side).
  static constexpr const char* kDays[7] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
  const float calColW = 44.0F;
  const float calDayX0 = 32.0F; // card x=16 + 16px left padding
  for (int di = 0; di < 7; ++di) {
    auto dayLbl = ui::label({.text = kDays[di], .fontSize = 11.0F,
                             .color = ColorSpec{.fixed = kNotchTextMuted}});
    dayLbl->measure(instance.surface->renderTarget().renderer());
    dayLbl->setPosition(calDayX0 + static_cast<float>(di) * calColW + (calColW - dayLbl->width()) * 0.5F,
                        44.0F);
    t->addChild(std::move(dayLbl));
  }

  // Day grid: rebuild via helper so month navigation can refresh it.
  rebuildNotchTabCalendarDayGrid(instance);

  // Right card: selected date + reminders.
  auto rightCard = ui::box({.fill = ColorSpec{.fixed = kNotchCard},
                            .border = ColorSpec{.fixed = kNotchHairline}, .borderWidth = 1.0F,
                            .radius = 14.0F, .width = 600.0F, .height = 192.0F});
  rightCard->setPosition(368.0F, 6.0F);
  t->addChild(std::move(rightCard));

  d.calSelectedDateLabel = static_cast<Label*>(t->addChild(ui::label({.text = "", .fontSize = 13.0F,
                                                                       .fontWeight = FontWeight::Bold,
                                                                       .color = ColorSpec{.fixed = kNotchText}})));
  d.calSelectedDateLabel->setPosition(384.0F, 14.0F);

  // Reminder input bar.
  d.calReminderInputPill = static_cast<Node*>(t->addChild(ui::box({.fill = ColorSpec{.fixed = kNotchCard},
                                                                    .border = ColorSpec{.fixed = kNotchHairline},
                                                                    .borderWidth = 1.0F,
                                                                    .radius = 10.0F,
                                                                    .width = 568.0F, .height = 36.0F})));
  d.calReminderInputPill->setPosition(384.0F, 48.0F);

  auto reminderInput = ui::input({.placeholder = "Add a reminder for this date and press Enter...",
                                  .fontSize = 13.0F, .controlHeight = 32.0F, .width = 536.0F});
  reminderInput->setPosition(384.0F + 16.0F, 48.0F + 2.0F);
  reminderInput->setMultiline(true);  // Enable multiline so setSubmitOnEnter works for Enter key
  reminderInput->setSubmitOnEnter(true);
  reminderInput->setFrameVisible(false);
  reminderInput->setOnSubmit([this, &d](const std::string& text) {
    std::string trimmed = text;
    while (!trimmed.empty() && (trimmed.back() == ' ' || trimmed.back() == '\t' ||
                                trimmed.back() == '\n' || trimmed.back() == '\r')) {
      trimmed.pop_back();
    }
    while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) {
      trimmed.erase(trimmed.begin());
    }
    if (trimmed.empty()) return;

    auto key = std::format("{:04d}-{:02d}-{:02d}", d.calYear, d.calMonth, d.calSelectedDay);
    std::filesystem::path remindersPath = m_shelfDir.parent_path() / "calendar_reminders.json";

    // Load existing reminders (handles both legacy plain-string and new object format).
    std::map<std::string, std::vector<CalReminder>> allReminders;
    {
      std::ifstream ifs(remindersPath);
      if (ifs) {
        std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        std::size_t pos = 0;
        while ((pos = content.find('"', pos)) != std::string::npos) {
          std::size_t kend = content.find('"', pos + 1);
          if (kend == std::string::npos) break;
          std::string candidate = content.substr(pos + 1, kend - pos - 1);
          std::size_t after = content.find(':', kend + 1);
          if (after != std::string::npos && content.find('[', after) != std::string::npos &&
              candidate.size() == 10 && candidate[4] == '-' && candidate[7] == '-') {
            auto items = parseCalRemindersForDate(content, candidate);
            if (!items.empty()) allReminders.emplace(candidate, std::move(items));
          }
          pos = kend + 1;
        }
      }
    }

    // Add new reminder with creation timestamp.
    allReminders[key].push_back(CalReminder{.text = trimmed, .createdAt = currentUtcIso8601()});

    // Save back in the new object format (migrates legacy entries on write).
    std::ofstream ofs(remindersPath);
    if (ofs) {
      ofs << serializeCalReminders(allReminders);
    }

    d.calReminderInput->setValue("");
    d.calRemindersSnapshotHash = "0";
  });
  // Focus + commit on click so typing reminders works.
  auto* reminderInputArea = reminderInput->inputArea();
  reminderInputArea->setOnClick([this, &instance, reminderInputArea](const InputArea::PointerData&) {
    instance.surface->setKeyboardInteractivity(LayerShellKeyboard::OnDemand);
    instance.inputDispatcher.setFocus(reminderInputArea);
  });
  d.calReminderInput = static_cast<Input*>(t->addChild(std::move(reminderInput)));
  d.calReminderList = static_cast<ScrollView*>(t->addChild(ui::scrollView({
                                                              .contentScale = scale,
                                                              .scrollbarVisible = false,
                                                              .reserveScrollbarGutter = true,
                                                              .width = 568.0F, .height = 96.0F,
                                                             .configure = [](ScrollView& sv) {
                                                               sv.clearFill();
                                                               sv.clearBorder();
                                                             },
                                                           })));
  d.calReminderList->setPosition(384.0F, 92.0F);
}

void Bar::rebuildNotchTabCalendarDayGrid(BarInstance& instance) {
  auto& d = instance.notchDashboard;
  Node* t = d.tabs[6];
  auto now = std::chrono::system_clock::now();
  std::time_t nowTime = std::chrono::system_clock::to_time_t(now);
  std::tm tm = *std::localtime(&nowTime);
  const int todayYear = tm.tm_year + 1900;
  const int todayMonth = tm.tm_mon + 1;
  const int todayDay = tm.tm_mday;

  // Clear any previous day cells.
  for (auto* cell : d.calDayCells) {
    t->removeChild(cell);
  }
  d.calDayCells.clear();

  auto daysInMonth = [](int year, int month) -> int {
    static constexpr int days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month == 2 && ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0)) {
      return 29;
    }
    return days[month - 1];
  };
  const int dim = daysInMonth(d.calYear, d.calMonth);
  std::tm firstDay = {};
  firstDay.tm_year = d.calYear - 1900;
  firstDay.tm_mon = d.calMonth - 1;
  firstDay.tm_mday = 1;
  std::mktime(&firstDay);
  const int startCol = firstDay.tm_wday; // 0=Sun..6=Sat, matches kDays order

  const float calColW = 44.0F;
  const float calDayX0 = 32.0F; // card x=16 + 16px left padding
  const float cellW = calColW;
  const float cellH = 22.0F;
  const float gridY0 = 66.0F;
  const float todayPillW = 26.0F;
  const float todayPillH = 20.0F;

  Renderer& renderer = instance.surface->renderTarget().renderer();

  for (int day = 1; day <= dim; ++day) {
    const int row = (startCol + day - 1) / 7;
    const int col = (startCol + day - 1) % 7;
    const float x = calDayX0 + static_cast<float>(col) * cellW;
    const float y = gridY0 + static_cast<float>(row) * cellH;

    bool isSelected = (d.calSelectedDay == day);
    bool isToday = (d.calYear == todayYear && d.calMonth == todayMonth && day == todayDay);

    // Compute exact cell center so the today pill and day number align perfectly.
    const float cellCenterX = x + cellW * 0.5F;
    const float cellCenterY = y + cellH * 0.5F;

    // Background pill: today = white, selected non-today = white too.
    if (isSelected || isToday) {
      ColorSpec pillFill = ColorSpec{.fixed = rgbHex(0xFFFFFF)};
      if (isToday) {
        // Compact today pill centered exactly behind the day number.
        auto pill = ui::box({.fill = pillFill, .radius = 6.0F,
                             .width = todayPillW, .height = todayPillH});
        pill->setPosition(cellCenterX - todayPillW * 0.5F,
                          cellCenterY - todayPillH * 0.5F);
        d.calDayCells.push_back(t->addChild(std::move(pill)));
      } else {
        auto pill = ui::box({.fill = pillFill, .radius = 6.0F,
                             .width = todayPillW, .height = todayPillH});
        pill->setPosition(cellCenterX - todayPillW * 0.5F,
                          cellCenterY - todayPillH * 0.5F);
        d.calDayCells.push_back(t->addChild(std::move(pill)));
      }
    }

    auto dayNum = ui::label({.text = std::to_string(day), .fontSize = 12.0F,
                             .fontWeight = FontWeight::Bold,
                             .color = ColorSpec{.fixed = (isToday || isSelected) ? rgbHex(0x000000)
                                                                                  : kNotchTextMuted}});
    dayNum->measure(renderer);
    dayNum->setPosition(cellCenterX - dayNum->width() * 0.5F,
                        cellCenterY - dayNum->height() * 0.5F);
    d.calDayCells.push_back(t->addChild(std::move(dayNum)));

    auto area = ui::inputArea({.x = x, .y = y, .width = cellW, .height = cellH,
                               .onClick = [this, &d, day, &instance](const InputArea::PointerData&) {
                                 d.calSelectedDay = day;
                                 d.calRemindersSnapshotHash = "0";
                                 rebuildNotchTabCalendarDayGrid(instance);
                               }});
    d.calDayCells.push_back(t->addChild(std::move(area)));
  }
}

// ===========================================================================
// Tab 7 — Search / App Launcher
// ===========================================================================
void Bar::buildNotchTabSearch(BarInstance& instance) {
  auto& d = instance.notchDashboard;
  Node* t = d.tabs[7];
  const float scale = static_cast<float>(instance.scale);

  // Search bar.
  auto searchBar = ui::box({.fill = ColorSpec{.fixed = kNotchCard},
                            .border = ColorSpec{.fixed = kNotchHairline}, .borderWidth = 1.0F,
                            .radius = 10.0F, .width = 952.0F, .height = 36.0F});
  searchBar->setPosition(16.0F, 4.0F);
  t->addChild(std::move(searchBar));

  auto searchGlyph = ui::glyph({.glyph = "search", .glyphSize = 16.0F,
                                .color = ColorSpec{.fixed = kNotchTextMuted}});
  searchGlyph->setPosition(32.0F, 4.0F + (36.0F - 16.0F) * 0.5F);
  t->addChild(std::move(searchGlyph));

  auto input = ui::input({.placeholder = "Search applications...", .fontSize = 13.0F,
                          .controlHeight = 32.0F, .width = 900.0F});
  input->setPosition(56.0F, 4.0F + 2.0F);
  input->setFrameVisible(false);
  input->setSubmitOnEnter(true);
  d.searchInput = static_cast<Input*>(t->addChild(std::move(input)));

  // App results list container (scrollable).
  auto resultsScroll = ui::scrollView({
      .scrollbarVisible = true,
      .width = kNotchContentW - 32.0F,
      .height = kNotchContentH - 52.0F,
  });
  d.searchResultsList = static_cast<ScrollView*>(t->addChild(std::move(resultsScroll)));
  d.searchResultsList->setPosition(16.0F, 46.0F);
  auto* resultsContent = d.searchResultsList->content();
  resultsContent->setDirection(FlexDirection::Vertical);
  resultsContent->setGap(4.0F * scale);

  // Scan /usr/share/applications for .desktop files.
  const std::string appDir = "/usr/share/applications";
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(appDir, ec)) {
    if (ec || !entry.is_regular_file()) continue;
    std::string path = entry.path().string();
    if (path.size() < 9 || path.substr(path.size() - 8) != ".desktop") continue;
    std::ifstream ifs(path);
    std::string name, exec;
    std::string ln;
    while (std::getline(ifs, ln)) {
      if (ln.rfind("Name=", 0) == 0) name = ln.substr(5);
      else if (ln.rfind("Exec=", 0) == 0) {
        exec = ln.substr(5);
        auto pct = exec.find('%');
        if (pct != std::string::npos) exec = exec.substr(0, pct);
      }
    }
    if (!name.empty() && !exec.empty()) {
      d.searchAllApps.push_back(NotchDashboard::SearchApp{std::move(name), std::move(exec), std::move(path)});
    }
  }

  const float cardH = 44.0F;

  auto clearResults = [&]() {
    if (d.searchResultsList != nullptr) {
      auto* content = d.searchResultsList->content();
      while (!content->children().empty()) {
        content->removeChild(content->children().front().get());
      }
    }
    d.searchResultNodes.clear();
    d.searchAppCards.clear();
    // The while loop above already removed d.searchEmptyLabel from content.
    d.searchEmptyLabel = nullptr;
    d.searchEmptyShown = false;
  };

  auto rebuildResults = [&](const std::string& query) {
    clearResults();

    std::string qLower = query;
    std::transform(qLower.begin(), qLower.end(), qLower.begin(), [](unsigned char c) { return std::tolower(c); });

    if (d.searchResultsList == nullptr) {
      return;
    }
    auto* content = d.searchResultsList->content();

    std::size_t shown = 0;
    for (const auto& app : d.searchAllApps) {
      std::string nameLower = app.name;
      std::transform(nameLower.begin(), nameLower.end(), nameLower.begin(), [](unsigned char c) { return std::tolower(c); });
      if (!query.empty() && nameLower.find(qLower) == std::string::npos) continue;

      auto card = ui::box({.fill = ColorSpec{.fixed = kNotchCard},
                           .border = ColorSpec{.fixed = kNotchHairline}, .borderWidth = 1.0F,
                           .radius = 8.0F, .width = kNotchContentW - 32.0F, .height = cardH});
      auto* cardPtr = static_cast<Box*>(content->addChild(std::move(card)));
      d.searchAppCards.push_back(cardPtr);
      d.searchResultNodes.push_back(cardPtr);

      auto appIcon = ui::glyph({.glyph = "apps", .glyphSize = 20.0F,
                                .color = ColorSpec{.fixed = kNotchText}});
      appIcon->setPosition(32.0F, (cardH - 20.0F) * 0.5F);
      auto* iconPtr = static_cast<Glyph*>(cardPtr->addChild(std::move(appIcon)));
      d.searchResultNodes.push_back(iconPtr);

      auto appNameLbl = ui::label({.text = app.name, .fontSize = 14.0F,
                                   .fontWeight = FontWeight::Bold, .color = ColorSpec{.fixed = kNotchText}});
      appNameLbl->setPosition(64.0F, 6.0F);
      auto* namePtr = static_cast<Label*>(cardPtr->addChild(std::move(appNameLbl)));
      d.searchResultNodes.push_back(namePtr);

      auto appExecLbl = ui::label({.text = app.exec, .fontSize = 11.0F,
                                   .color = ColorSpec{.fixed = kNotchTextMuted}});
      appExecLbl->setPosition(64.0F, 24.0F);
      auto* execPtr = static_cast<Label*>(cardPtr->addChild(std::move(appExecLbl)));
      d.searchResultNodes.push_back(execPtr);

      auto area = ui::inputArea({.x = 0.0F, .y = 0.0F,
                                 .width = kNotchContentW - 32.0F, .height = cardH,
                                 .onClick = [this, exec = app.exec](const InputArea::PointerData&) {
                                   std::string cmd = exec + " &";
                                   std::system(cmd.c_str());
                                 }});
      auto* areaPtr = static_cast<InputArea*>(cardPtr->addChild(std::move(area)));
      d.searchResultNodes.push_back(areaPtr);

      ++shown;
    }

    if (shown == 0 && !d.searchEmptyShown) {
      d.searchEmptyLabel = static_cast<Label*>(content->addChild(ui::label({.text = "No applications found.",
                                                                            .fontSize = 13.0F,
                                                                            .color = ColorSpec{.fixed = kNotchTextMuted}})));
      d.searchEmptyLabel->setPosition(16.0F, 60.0F);
      d.searchResultNodes.push_back(d.searchEmptyLabel);
      d.searchEmptyShown = true;
    }
  };

  d.searchInput->setOnChange([this, &d, rebuildResults](const std::string& text) {
    rebuildResults(text);
  });
  d.searchInput->setOnSubmit([this, &d](const std::string& /*text*/) {
    if (!d.searchAllApps.empty()) {
      std::string cmd = d.searchAllApps[0].exec + " &";
      std::system(cmd.c_str());
    }
  });

  // Show all apps initially.
  rebuildResults("");
}

// ===========================================================================
// Tab 8 — Sound & Per-App Audio
// ===========================================================================
void Bar::buildNotchTabSound(BarInstance& instance) {
  auto& d = instance.notchDashboard;
  Node* t = d.tabs[8];
  Renderer& renderer = instance.surface->renderTarget().renderer();

  // ---- Top master audio bar (y = 4, h = 36, full content width) ----
  auto strip = ui::node({.x = 0.0F, .y = 0.0F, .width = kNotchContentW, .height = 36.0F,
                         .participatesInLayout = false});
  auto* sp = strip.get();

  // Output sink selector pill: x = 16, y = 4, w = 290, h = 36, radius 10,
  // fill #141416, 1px #2B2B2F border.
  auto sinkPill = ui::box({.fill = ColorSpec{.fixed = rgbHex(0x141416)},
                           .border = ColorSpec{.fixed = rgbHex(0x2B2B2F)}, .borderWidth = 1.0F,
                           .radius = 10.0F, .width = 290.0F, .height = 36.0F});
  sinkPill->setPosition(16.0F, 4.0F);
  sp->addChild(std::move(sinkPill));

  d.soundSinkName = static_cast<Label*>(sp->addChild(ui::label({.text = "", .fontSize = 13.0F,
                                                                  .fontWeight = FontWeight::Bold,
                                                                  .color = ColorSpec{.fixed = kNotchText},
                                                                  .maxWidth = 246.0F, .maxLines = 1,
                                                                  .ellipsize = TextEllipsize::End})));
  d.soundSinkName->measure(renderer);
  const float sinkNameY = (36.0F - d.soundSinkName->height()) * 0.5F;
  d.soundSinkName->setPosition(24.0F, sinkNameY);

  d.soundSinkChevronGlyph = static_cast<Glyph*>(sp->addChild(ui::glyph({.glyph = "chevron-down",
                                                                          .glyphSize = 14.0F,
                                                                          .color = ColorSpec{.fixed = kNotchTextMuted}})));
  d.soundSinkChevronGlyph->setPosition(286.0F, 11.0F);

  auto sinkArea = ui::inputArea({.x = 16.0F, .y = 4.0F, .width = 290.0F, .height = 36.0F,
                                 .onClick = notchVoidClick([this, &instance, &d]() {
                                   openNotchSinkDropdown(instance, d.soundSinkChevronGlyph);
                                 })});
  sp->addChild(std::move(sinkArea));

  // Output mute toggle: x = 318, y = 6, 32x32, centered on the y = 22 line.
  float masterVol = 0.65F;
  if (m_audio != nullptr) {
    if (const auto* sink = m_audio->defaultSink()) {
      masterVol = std::clamp(sink->volume, 0.0f, 1.0f);
    }
  }
  auto masterMuteBtn = this->makeHoverButton(instance, "volume", &d.soundMasterMuteGlyph,
      [this]() {
        if (m_audio != nullptr) {
          if (const auto* sink = m_audio->defaultSink()) {
            m_audio->setMuted(!sink->muted);
          }
        }
      },
      32.0F, 16.0F);
  masterMuteBtn->setPosition(318.0F, 6.0F);
  masterMuteBtn->layout(renderer);
  d.soundMasterMuteBtn = masterMuteBtn.get();
  sp->addChild(std::move(masterMuteBtn));

  // Long master output slider: x = 358, y = 12, w = 456, white fill.
  d.soundMasterVolume = static_cast<Slider*>(sp->addChild(ui::slider({
      .minValue = 0.0F, .maxValue = 1.0F, .step = 0.01F, .value = masterVol,
      .trackHeight = Style::sliderTrackHeight, .thumbSize = Style::sliderThumbSize,
      .controlHeight = Style::controlHeightSm, .width = 456.0F,
      .onValueChanged = [this](double value) {
        if (m_audio != nullptr) m_audio->setVolume(static_cast<float>(value));
      },
      .configure = [](Slider& slider) {
        slider.setFillColor(ColorSpec{.fixed = kNotchText});
        slider.setTrackColor(scaleAlpha(ColorSpec{.fixed = kNotchText}, 0.30F));
      },
  })));
  d.soundMasterVolume->setPosition(358.0F, 12.0F);

  // Numeric master volume readout: x = 822, y = 14, w = 36, right-aligned, white, integer 0-100.
  d.soundMasterPct = static_cast<Label*>(sp->addChild(ui::label({.text = "100", .fontSize = 13.0F,
                                                                   .color = ColorSpec{.fixed = kNotchText},
                                                                   .minWidth = 36.0F})));
  d.soundMasterPct->setTextAlign(TextAlign::End);
  d.soundMasterPct->measure(renderer);
  d.soundMasterPct->setPosition(822.0F, 14.0F);

  // Microphone mute toggle: x = 876, y = 6, 32x32, centered on the y = 22 line.
  // Left-click toggles the default source mute; right-click opens the input source picker.
  auto micMuteBtn = this->makeHoverButton(instance, "microphone", &d.soundMicMuteGlyph,
      [this]() {
        if (m_audio != nullptr) {
          if (const auto* source = m_audio->defaultSource()) {
            m_audio->setSourceMuted(source->id, !source->muted);
          }
        }
      },
      32.0F, 16.0F,
      [this, &instance, &d](const InputArea::PointerData& data) {
        if (data.button == BTN_RIGHT) {
          openNotchSourceDropdown(instance, d.soundMicMuteGlyph);
        }
      });
  micMuteBtn->setPosition(876.0F, 6.0F);
  micMuteBtn->layout(renderer);
  d.soundMicMuteBtn = micMuteBtn.get();
  sp->addChild(std::move(micMuteBtn));

  // Audio settings gear: x = 916, y = 6, 32x32 → Control Center audio panel.
  auto settingsBtn = this->makeHoverButton(instance, "settings", nullptr,
      []() { PanelManager::instance().togglePanel("control-center"); },
      32.0F, 16.0F);
  settingsBtn->setPosition(916.0F, 6.0F);
  settingsBtn->layout(renderer);
  d.soundSettingsBtn = settingsBtn.get();
  sp->addChild(std::move(settingsBtn));

  t->addChild(std::move(strip));

  // "APPLICATIONS" section header beneath the top master bar.
  auto appsHeader = static_cast<Label*>(t->addChild(ui::label({.text = "APPLICATIONS",
                                                                 .fontSize = 10.0F,
                                                                 .fontWeight = FontWeight::Bold,
                                                                 .color = ColorSpec{.fixed = kNotchTextMuted}})));
  appsHeader->setPosition(18.0F, 56.0F);

  // Empty-state label (hidden when streams exist).
  d.soundEmptyLabel = static_cast<Label*>(t->addChild(ui::label({.text = "No active audio applications",
                                                                 .fontSize = 13.0F,
                                                                 .color = ColorSpec{.fixed = rgbHex(0x8E8E93)}})));
  d.soundEmptyLabel->measure(renderer);
  d.soundEmptyLabel->setPosition(16.0F + (952.0F - d.soundEmptyLabel->width()) * 0.5F,
                                 78.0F + (122.0F - d.soundEmptyLabel->height()) * 0.5F);
  d.soundEmptyLabel->setVisible(false);

  // ---- Clipped app list viewport (y = 78 .. 200) ----
  d.soundAppsViewport = static_cast<Node*>(t->addChild(ui::node({.x = 16.0F, .y = 78.0F,
                                                                 .width = 952.0F, .height = 122.0F,
                                                                  .participatesInLayout = false})));
  d.soundAppsViewport->setClipChildren(true);

  // ---- Per-app stream rows container (inside soundAppsViewport) ----
  d.soundStreamList = static_cast<Node*>(d.soundAppsViewport->addChild(ui::node({.x = 0.0F, .y = 0.0F,
                                                                                 .width = 952.0F, .height = 146.0F,
                                                                                  .participatesInLayout = false})));
}


// ===========================================================================
// Tab 9 — Bluetooth Devices
// ===========================================================================
void Bar::buildNotchTabBluetooth(BarInstance& instance) {
  auto& d = instance.notchDashboard;
  Node* t = d.tabs[9];
  Renderer& renderer = instance.surface->renderTarget().renderer();

  // ===== Left Card — Connected Devices & Power Controls (x = 16, y = 6, w = 340, h = 192) =====
  auto leftCard = ui::box({.fill = ColorSpec{.fixed = rgbHex(0x141416)},
                            .border = ColorSpec{.fixed = rgbHex(0x2B2B2F)}, .borderWidth = 1.0F,
                            .radius = 14.0F, .width = 340.0F, .height = 192.0F});
  leftCard->setPosition(16.0F, 6.0F);
  d.btConnectedCard = static_cast<Box*>(t->addChild(std::move(leftCard)));

  // Top Control Header (midline y = 24).
  // "Connected" title (x = 32, y = 17).
  auto connHeader = static_cast<Label*>(t->addChild(ui::label({.text = "Connected",
                                                                   .fontSize = 14.0F,
                                                                   .fontWeight = FontWeight::Bold,
                                                                   .color = ColorSpec{.fixed = kNotchText}})));
  connHeader->setPosition(32.0F, 17.0F);

  // Custom high-contrast Power Toggle Switch (x = 262, y = 13, w = 40, h = 22, radius = 11).
  bool btPowered = (m_bluetooth != nullptr && m_bluetooth->state().powered);
  float tgX = 262.0F, tgY = 13.0F, tgW = 40.0F, tgH = 22.0F;

  // Hover pill behind the power toggle track.
  auto powerHoverPill = ui::box({.fill = scaleAlpha(ColorSpec{.fixed = kNotchPill}, 0.0F),
                                .radius = 13.0F, .width = 48.0F, .height = 30.0F,
                                .participatesInLayout = false});
  powerHoverPill->setPosition(tgX - 4.0F, tgY - 4.0F);
  powerHoverPill->setVisible(false);
  auto* powerHoverPillPtr = static_cast<Box*>(t->addChild(std::move(powerHoverPill)));

  auto track = ui::box({.fill = ColorSpec{.fixed = btPowered ? rgbHex(0xFFFFFF) : rgbHex(0x222225)},
                        .border = ColorSpec{.fixed = rgbHex(0x3A3A3F)}, .borderWidth = 1.0F,
                        .radius = 11.0F, .width = tgW, .height = tgH});
  track->setPosition(tgX, tgY);
  d.btPowerTrack = static_cast<Box*>(t->addChild(std::move(track)));

  float thumbSize = 18.0F;
  float thumbX = btPowered ? (tgX + tgW - thumbSize - 2.0F) : (tgX + 2.0F);
  float thumbY = tgY + 2.0F;
  auto thumb = ui::box({.fill = ColorSpec{.fixed = btPowered ? rgbHex(0x000000) : rgbHex(0x8E8E93)},
                        .radius = thumbSize * 0.5F, .width = thumbSize, .height = thumbSize});
  thumb->setPosition(thumbX, thumbY);
  d.btPowerThumb = static_cast<Box*>(t->addChild(std::move(thumb)));

  auto toggleArea = ui::inputArea({.x = tgX, .y = tgY, .width = tgW, .height = tgH,
                                   .onEnter = [this, inst = &instance, pill = powerHoverPillPtr](const InputArea::PointerData&) {
                                     if (inst != nullptr) this->animateNotchHoverPill(*inst, pill, true);
                                   },
                                   .onLeave = [this, inst = &instance, pill = powerHoverPillPtr]() {
                                     if (inst != nullptr) this->animateNotchHoverPill(*inst, pill, false);
                                   },
                                   .onClick = notchVoidClick([this]() {
                                     if (m_bluetooth != nullptr)
                                       m_bluetooth->setPowered(!m_bluetooth->state().powered);
                                   })});
  d.btPowerToggleArea = static_cast<InputArea*>(toggleArea.get());
  t->addChild(std::move(toggleArea));

  // Settings gear button (x = 312, y = 17, 26x26).
  {
    auto pill = makeHoverButton(instance, "settings", nullptr,
        []() { PanelManager::instance().togglePanel("control-center"); },
        26.0F, 13.0F);
    d.btSettingsBtn = pill.get();
    d.btSettingsBtn->setPosition(312.0F, 17.0F);
    t->addChild(std::move(pill));
  }

  // Connected device telemetry rows viewport (y = 50..186).
  d.btConnectedViewport = static_cast<Node*>(t->addChild(ui::node({.x = 16.0F, .y = 50.0F,
                                                                   .width = 340.0F, .height = 136.0F,
                                                                    .participatesInLayout = false})));
  d.btConnectedViewport->setClipChildren(true);

  d.btConnectedList = static_cast<Node*>(d.btConnectedViewport->addChild(ui::node({.x = 0.0F, .y = 0.0F,
                                                                                   .width = 340.0F,
                                                                                   .participatesInLayout = false})));

  // ===== Right Card — Unified Scrollable Paired & Available Devices List (x = 368, y = 6, w = 600, h = 192) =====
  auto rightCard = ui::box({.fill = ColorSpec{.fixed = rgbHex(0x141416)},
                            .border = ColorSpec{.fixed = rgbHex(0x2B2B2F)}, .borderWidth = 1.0F,
                            .radius = 14.0F, .width = 600.0F, .height = 192.0F});
  rightCard->setPosition(368.0F, 6.0F);
  d.btDevicesCard = static_cast<Box*>(t->addChild(std::move(rightCard)));

  // Header Row (midline y = 26).
  // "Devices" title (x = 384, y = 17).
  auto devHeader = static_cast<Label*>(t->addChild(ui::label({.text = "Devices",
                                                                   .fontSize = 14.0F,
                                                                   .fontWeight = FontWeight::Bold,
                                                                   .color = ColorSpec{.fixed = kNotchText}})));
  devHeader->setPosition(384.0F, 17.0F);

  // Live Search TextInput pill (x = 460, y = 12, w = 230, h = 28).
  auto searchPill = ui::box({.fill = ColorSpec{.fixed = rgbHex(0x1A1A1D)},
                             .border = ColorSpec{.fixed = rgbHex(0x2B2B2F)}, .borderWidth = 1.0F,
                             .radius = 8.0F, .width = 230.0F, .height = 28.0F});
  searchPill->setPosition(460.0F, 12.0F);
  t->addChild(std::move(searchPill));

  // Search glyph (x = 470, y = 19 inside pill at y=12).
  auto searchGlyph = ui::glyph({.glyph = "search", .glyphSize = 14.0F,
                                 .color = ColorSpec{.fixed = kNotchTextMuted}});
  searchGlyph->setPosition(470.0F, 19.0F);
  t->addChild(std::move(searchGlyph));

  d.btSearchInput = static_cast<Input*>(t->addChild(ui::input({
      .placeholder = "Search devices...",
      .fontSize = 12.0F,
      .frameVisible = false,
      .width = 192.0F, .height = 28.0F,
      .onChange = [this, &d](const std::string& value) { d.btSearchText = value; },
  })));
  d.btSearchInput->setPosition(479.0F, 12.0F);
  d.btSearchInput->setValue(d.btSearchText);
  d.btSearchInput->layout(renderer);

  // "Scanning..." status label (x = 702, y = 18).
  d.btScanningStatus = static_cast<Label*>(t->addChild(ui::label({.text = "",
                                                                     .fontSize = 11.0F,
                                                                     .color = ColorSpec{.fixed = kNotchTextMuted}})));
  d.btScanningStatus->setPosition(702.0F, 18.0F);

  // Right-aligned Scan pill button (x = 860, y = 12, w = 92, h = 28).
  {
    // Hover pill behind the scan button.
    auto scanHoverPill = ui::box({.fill = scaleAlpha(ColorSpec{.fixed = kNotchPill}, 0.0F),
                                  .radius = 10.0F, .width = 96.0F, .height = 32.0F,
                                  .participatesInLayout = false});
    scanHoverPill->setPosition(858.0F, 10.0F);
    scanHoverPill->setVisible(false);
    auto* scanHoverPillPtr = static_cast<Box*>(t->addChild(std::move(scanHoverPill)));

    auto pill = ui::box({.fill = ColorSpec{.fixed = rgbHex(0x1C1C1F)},
                         .border = ColorSpec{.fixed = rgbHex(0x2B2B2F)}, .borderWidth = 1.0F,
                         .radius = 8.0F, .width = 92.0F, .height = 28.0F});
    pill->setPosition(860.0F, 12.0F);
    t->addChild(std::move(pill));

    auto scanGlyph = ui::glyph({.glyph = "bluetooth", .glyphSize = 14.0F,
                                 .color = ColorSpec{.fixed = kNotchText}});
    auto* scanGlyphPtr = scanGlyph.get();
    scanGlyph->measure(renderer);
    t->addChild(std::move(scanGlyph));

    auto scanLabel = static_cast<Label*>(t->addChild(ui::label({.text = "Scan",
                                                                   .fontSize = 13.0F,
                                                                   .color = ColorSpec{.fixed = kNotchText}})));
    scanLabel->measure(renderer);
    const float scanGap = 6.0F;
    const float scanGroupW = scanGlyphPtr->width() + scanGap + scanLabel->width();
    const float scanStartX = 860.0F + (92.0F - scanGroupW) * 0.5F;
    scanGlyphPtr->setPosition(scanStartX, 19.0F);
    scanLabel->setPosition(scanStartX + scanGlyphPtr->width() + scanGap, 18.0F);

    auto scanArea = ui::inputArea({.x = 860.0F, .y = 12.0F, .width = 92.0F, .height = 28.0F,
                                    .onEnter = [this, inst = &instance, pill = scanHoverPillPtr](const InputArea::PointerData&) {
                                      if (inst != nullptr) this->animateNotchHoverPill(*inst, pill, true);
                                    },
                                    .onLeave = [this, inst = &instance, pill = scanHoverPillPtr]() {
                                      if (inst != nullptr) this->animateNotchHoverPill(*inst, pill, false);
                                    },
        .onClick = notchVoidClick([this, &instance]() {
          if (m_bluetooth == nullptr) {
            return;
          }
          auto& dash = instance.notchDashboard;
          if (!m_bluetooth->state().powered) {
            kLog.info("bluetooth powering on before scan");
            dash.m_bluetoothScanRequested = true;
            dash.m_bluetoothPowerOnPending = false;
            instance.notchDashboard.needsBluetoothRefresh = true;
            return;
          }
          if (m_bluetooth->state().discovering) {
            kLog.info("bluetooth stopping discovery");
            dash.m_bluetoothScanRequested = false;
            dash.m_bluetoothPowerOnPending = false;
            m_bluetooth->stopDiscovery();
            instance.notchDashboard.needsBluetoothRefresh = true;
            return;
          }
          kLog.info("bluetooth scan triggered");
          dash.m_bluetoothScanRequested = true;
          instance.notchDashboard.needsBluetoothRefresh = true;
        })});
    d.btScanArea = static_cast<InputArea*>(scanArea.get());
    t->addChild(std::move(scanArea));
  }

  // Unified vertically scrollable device list (y = 48..188).
  d.btDevicesViewport = static_cast<Node*>(t->addChild(ui::node({.x = 368.0F, .y = 48.0F,
                                                                  .width = 600.0F, .height = 140.0F,
                                                                   .participatesInLayout = false})));
  d.btDevicesViewport->setClipChildren(true);

  d.btDevicesList = static_cast<Node*>(d.btDevicesViewport->addChild(ui::node({.x = 0.0F, .y = 0.0F,
                                                                               .width = 600.0F,
                                                                               .participatesInLayout = false})));
  d.btDevicesList->setClipChildren(true);

  // 3 fixed row slots (y = 0, 46, 92 within list node).
  for (int i = 0; i < 3; ++i) {
    auto slot = ui::box({.fill = ColorSpec{.fixed = rgbHex(0x1A1A1D)},
                          .border = ColorSpec{.fixed = rgbHex(0x2B2B2F)}, .borderWidth = 1.0F,
                          .radius = 10.0F, .width = 560.0F, .height = 40.0F});
    slot->setPosition(20.0F, static_cast<float>(i) * 46.0F);
    slot->setVisible(false);
    d.btDeviceSlots[i] = static_cast<Box*>(d.btDevicesList->addChild(std::move(slot)));
  }

  // "No matching devices" empty state, shown when the live search filter matches nothing.
  d.btNoMatchesLabel = static_cast<Label*>(d.btDevicesList->addChild(ui::label({
      .text = "No matching devices.",
      .fontSize = 13.0F,
      .color = ColorSpec{.fixed = kNotchTextMuted},
  })));
  d.btNoMatchesLabel->setVisible(false);
}
// ===========================================================================
// Tab 10 — System Performance
// ===========================================================================
void Bar::buildNotchTabSystem(BarInstance& instance) {
  auto& d = instance.notchDashboard;
  Node* t = d.tabs[10];

  const float cardW = 229.0F;
  const float cardH = 192.0F;
  const float cardStep = 241.0F;
  const float cardY = 6.0F;

  static constexpr const char* kMetricTitles[4] = {"CPU", "Memory", "GPU", "Disk & Network"};
  for (int i = 0; i < 4; ++i) {
    auto card = ui::box({.fill = ColorSpec{.fixed = kNotchCard},
                         .border = ColorSpec{.fixed = kNotchHairline}, .borderWidth = 1.0F,
                         .radius = 14.0F, .width = cardW, .height = cardH});
    card->setPosition(16.0F + static_cast<float>(i) * cardStep, cardY);
    auto* cardPtr = static_cast<Box*>(t->addChild(std::move(card)));
    d.toolCards[i] = cardPtr;

    auto title = ui::label({.text = kMetricTitles[i], .fontSize = 13.0F,
                            .fontWeight = FontWeight::Bold, .color = ColorSpec{.fixed = kNotchText}});
    title->setPosition(16.0F + static_cast<float>(i) * cardStep + 16.0F, cardY + 14.0F);
    t->addChild(std::move(title));
  }

  // CPU row.
  d.sysCpuPct = static_cast<Label*>(t->addChild(ui::label({.text = "0%", .fontSize = 28.0F,
                                                            .fontWeight = FontWeight::Bold,
                                                            .color = ColorSpec{.fixed = kNotchText}})));
  d.sysCpuPct->setPosition(32.0F, cardY + 44.0F);
  d.sysCpuTemp = static_cast<Label*>(t->addChild(ui::label({.text = "— °C", .fontSize = 12.0F,
                                                             .color = ColorSpec{.fixed = kNotchTextMuted}})));
  d.sysCpuTemp->setPosition(32.0F, cardY + 80.0F);
  d.sysCpuLoad = static_cast<Label*>(t->addChild(ui::label({.text = "load: —", .fontSize = 12.0F,
                                                             .color = ColorSpec{.fixed = kNotchTextMuted}})));
  d.sysCpuLoad->setPosition(32.0F, cardY + 98.0F);
  d.sysCpuBar = static_cast<ProgressBar*>(t->addChild(ui::progressBar({
      .fill = ColorSpec{.fixed = kNotchText}, .radius = 3.0F, .progress = 0.0F,
      .width = 197.0F, .height = 6.0F})));
  d.sysCpuBar->setPosition(32.0F, cardY + 124.0F);

  // Memory row.
  d.sysMemUsed = static_cast<Label*>(t->addChild(ui::label({.text = "0 GiB", .fontSize = 28.0F,
                                                             .fontWeight = FontWeight::Bold,
                                                             .color = ColorSpec{.fixed = kNotchText}})));
  d.sysMemUsed->setPosition(16.0F + cardStep + 16.0F, cardY + 44.0F);
  d.sysMemTotal = static_cast<Label*>(t->addChild(ui::label({.text = "/ 0 GiB", .fontSize = 13.0F,
                                                              .color = ColorSpec{.fixed = kNotchTextMuted},
                                                            .width = cardW})));
  d.sysMemTotal->setTextAlign(TextAlign::End);
  d.sysMemTotal->setPosition(16.0F + cardStep + 16.0F, cardY + 48.0F);
  d.sysMemPct = static_cast<Label*>(t->addChild(ui::label({.text = "0%", .fontSize = 12.0F,
                                                            .color = ColorSpec{.fixed = kNotchTextMuted}})));
  d.sysMemPct->setPosition(16.0F + cardStep + 16.0F, cardY + 80.0F);
  d.sysMemBar = static_cast<ProgressBar*>(t->addChild(ui::progressBar({
      .fill = ColorSpec{.fixed = kNotchText}, .radius = 3.0F, .progress = 0.0F,
      .width = 197.0F, .height = 6.0F})));
  d.sysMemBar->setPosition(16.0F + cardStep + 16.0F, cardY + 124.0F);

  // GPU row.
  d.sysGpuPct = static_cast<Label*>(t->addChild(ui::label({.text = "0%", .fontSize = 28.0F,
                                                            .fontWeight = FontWeight::Bold,
                                                            .color = ColorSpec{.fixed = kNotchText}})));
  d.sysGpuPct->setPosition(16.0F + 2 * cardStep + 16.0F, cardY + 44.0F);
  d.sysGpuTemp = static_cast<Label*>(t->addChild(ui::label({.text = "— °C", .fontSize = 12.0F,
                                                             .color = ColorSpec{.fixed = kNotchTextMuted}})));
  d.sysGpuTemp->setPosition(16.0F + 2 * cardStep + 16.0F, cardY + 80.0F);
  d.sysGpuBar = static_cast<ProgressBar*>(t->addChild(ui::progressBar({
      .fill = ColorSpec{.fixed = kNotchText}, .radius = 3.0F, .progress = 0.0F,
      .width = 197.0F, .height = 6.0F})));
  d.sysGpuBar->setPosition(16.0F + 2 * cardStep + 16.0F, cardY + 124.0F);

  // Disk & Network row.
  d.sysDiskUsed = static_cast<Label*>(t->addChild(ui::label({.text = "0 GB", .fontSize = 28.0F,
                                                              .fontWeight = FontWeight::Bold,
                                                            .color = ColorSpec{.fixed = kNotchText}})));
  d.sysDiskUsed->setPosition(16.0F + 3 * cardStep + 16.0F, cardY + 44.0F);
  d.sysDiskTotal = static_cast<Label*>(t->addChild(ui::label({.text = "/ 0 GB", .fontSize = 13.0F,
                                                               .color = ColorSpec{.fixed = kNotchTextMuted}})));
  d.sysDiskTotal->setPosition(16.0F + 3 * cardStep + 90.0F, cardY + 48.0F);
  d.sysDiskPct = static_cast<Label*>(t->addChild(ui::label({.text = "0%", .fontSize = 12.0F,
                                                            .color = ColorSpec{.fixed = kNotchTextMuted}})));
  d.sysDiskPct->setPosition(16.0F + 3 * cardStep + 16.0F, cardY + 80.0F);
  d.sysDiskBar = static_cast<ProgressBar*>(t->addChild(ui::progressBar({
      .fill = ColorSpec{.fixed = kNotchText}, .radius = 3.0F, .progress = 0.0F,
      .width = 197.0F, .height = 6.0F})));
  d.sysDiskBar->setPosition(16.0F + 3 * cardStep + 16.0F, cardY + 124.0F);

  d.sysNetRx = static_cast<Label*>(t->addChild(ui::label({.text = "RX: 0 B/s", .fontSize = 11.0F,
                                                           .color = ColorSpec{.fixed = kNotchTextMuted}})));
  d.sysNetRx->setPosition(16.0F + 3 * cardStep + 16.0F, cardY + 100.0F);
  d.sysNetTx = static_cast<Label*>(t->addChild(ui::label({.text = "TX: 0 B/s", .fontSize = 11.0F,
                                                           .color = ColorSpec{.fixed = kNotchTextMuted}})));
  d.sysNetTx->setPosition(16.0F + 3 * cardStep + 16.0F, cardY + 116.0F);
}

// ===========================================================================
// Tab 11 — Snippets
// ===========================================================================
void Bar::buildNotchTabSnippets(BarInstance& instance) {
  auto& d = instance.notchDashboard;
  Node* t = d.tabs[11];

  // Left sidebar: snippet list.
  auto sidebar = ui::box({.fill = ColorSpec{.fixed = kNotchCard},
                          .border = ColorSpec{.fixed = kNotchHairline}, .borderWidth = 1.0F,
                          .radius = 14.0F, .width = 270.0F, .height = 192.0F});
  sidebar->setPosition(16.0F, 6.0F);
  t->addChild(std::move(sidebar));

  auto sideTitle = ui::label({.text = "Snippets", .fontSize = 14.0F,
                              .fontWeight = FontWeight::Bold, .color = ColorSpec{.fixed = kNotchText}});
  sideTitle->setPosition(32.0F, 14.0F);
  t->addChild(std::move(sideTitle));

  d.snippetsSidebar = static_cast<Node*>(t->addChild(ui::node({.x = 16.0F, .y = 44.0F,
                                                                 .width = 270.0F, .height = 148.0F,
                                                                 .clipChildren = true})));

  // Right editor.
  auto editorCard = ui::box({.fill = ColorSpec{.fixed = kNotchCard},
                             .border = ColorSpec{.fixed = kNotchHairline}, .borderWidth = 1.0F,
                             .radius = 14.0F, .width = 670.0F, .height = 192.0F});
  editorCard->setPosition(298.0F, 6.0F);
  t->addChild(std::move(editorCard));

  auto nameInput = ui::input({.placeholder = "Snippet name", .fontSize = 13.0F,
                              .controlHeight = 34.0F, .width = 638.0F});
  nameInput->setPosition(298.0F + 16.0F, 6.0F + 12.0F);
  nameInput->setFrameVisible(true);
  d.snippetsNameInput = static_cast<Input*>(t->addChild(std::move(nameInput)));

  auto textInput = ui::input({.placeholder = "Snippet text — {date}, {time} and {clipboard}",
                              .fontSize = 13.0F, .controlHeight = 108.0F, .width = 638.0F});
  textInput->setPosition(298.0F + 16.0F, 6.0F + 58.0F);
  textInput->setMultiline(true);
  textInput->setFrameVisible(true);
  d.snippetsTextInput = static_cast<Input*>(t->addChild(std::move(textInput)));

  // Bottom action pills.
  const float btnY = 6.0F + 162.0F;
  const float btnW = 140.0F;
  const float btnGap = 16.0F;
  float btnX = 298.0F + 16.0F;

  {
    auto btn = makeHoverButton(instance, "device-floppy", nullptr,
                               [this]() { kLog.info("snippets save"); },
                               btnW, 34.0F);
    d.snippetsSaveBtn = btn.get();
    d.snippetsSaveBtn->setPosition(btnX, btnY);
    t->addChild(std::move(btn));
  }
  btnX += btnW + btnGap;

  {
    auto btn = makeHoverButton(instance, "plus", nullptr,
                               [this]() { kLog.info("snippets new"); },
                               btnW, 34.0F);
    d.snippetsNewBtn = btn.get();
    d.snippetsNewBtn->setPosition(btnX, btnY);
    t->addChild(std::move(btn));
  }
  btnX += btnW + btnGap;

  {
    auto btn = makeHoverButton(instance, "clipboard", nullptr,
                               [this]() { kLog.info("snippets paste"); },
                               btnW, 34.0F);
    d.snippetsPasteBtn = btn.get();
    d.snippetsPasteBtn->setPosition(btnX, btnY);
    t->addChild(std::move(btn));
  }
  btnX += btnW + btnGap;

  {
    auto btn = makeHoverButton(instance, "trash", nullptr,
                               [this]() { kLog.info("snippets delete"); },
                               btnW, 34.0F);
    d.snippetsDeleteBtn = btn.get();
    d.snippetsDeleteBtn->setPosition(btnX, btnY);
    t->addChild(std::move(btn));
  }
}

// ===========================================================================
// Tab 12 — Tools
// ===========================================================================
void Bar::buildNotchTabTools(BarInstance& instance) {
  auto& d = instance.notchDashboard;
  Node* t = d.tabs[12];

  const float cardW = 470.0F;
  const float cardH = 68.0F;
  const float cardGap = 16.0F;
  const float cardX0 = 16.0F;
  const float cardY0 = 6.0F;

  static constexpr const char* kToolTitles[4] = {"Color eyedropper", "Screen capture",
                                                  "Clean keyboard", "Terminal"};
  static constexpr const char* toolSubtitles[4] = {
      "Click any pixel — the hex is copied",
      "Region -> clipboard and the shelf",
      "Lock input for 30 s (Esc unlocks)",
      "Launch terminal window"};
  static constexpr const char* toolGlyphs[4] = {"color-picker", "crop", "lock", "terminal"};

  for (int i = 0; i < 4; ++i) {
    const int row = i / 2;
    const int col = i % 2;
    const float x = cardX0 + static_cast<float>(col) * (cardW + cardGap);
    const float y = cardY0 + static_cast<float>(row) * (cardH + cardGap);

    auto card = ui::box({.fill = ColorSpec{.fixed = kNotchCard},
                         .border = ColorSpec{.fixed = kNotchHairline}, .borderWidth = 1.0F,
                         .radius = 12.0F, .width = cardW, .height = cardH});
    card->setPosition(x, y);
    auto* cardPtr = static_cast<Box*>(t->addChild(std::move(card)));
    d.toolCards[i] = cardPtr;

    auto glyph = notchIcon(t, x + 16.0F, y + (cardH - 18.0F) * 0.5F, 18.0F, toolGlyphs[i], kNotchText);
    (void)glyph;

    auto title = ui::label({.text = kToolTitles[i], .fontSize = 13.0F,
                            .fontWeight = FontWeight::Bold, .color = ColorSpec{.fixed = kNotchText}});
    title->setPosition(x + 48.0F, y + 12.0F);
    t->addChild(std::move(title));

    auto subtitle = ui::label({.text = toolSubtitles[i], .fontSize = 11.0F,
                               .color = ColorSpec{.fixed = kNotchTextMuted}});
    subtitle->setPosition(x + 48.0F, y + 30.0F);
    t->addChild(std::move(subtitle));

    auto area = ui::inputArea({.x = x, .y = y, .width = cardW, .height = cardH,
                               .onClick = [this, i](const InputArea::PointerData&) {
                                 switch (i) {
                                   case 0: std::system("hyprpicker -a 2>/dev/null &"); break;
                                   case 1: std::system("grim -g \"$(slurp)\" - | wl-copy 2>/dev/null &"); break;
                                   case 2: std::system("notify-send 'Keyboard locked' '30s' 2>/dev/null &"); break;
                                   case 3: {
                                     const char* term = std::getenv("TERMINAL");
                                     std::string cmd = (term ? term : "kitty");
                                     cmd += " &";
                                     std::system(cmd.c_str());
                                     break;
                                   }
                                 }
                               }});
    t->addChild(std::move(area));
  }

  // Bottom toggle row.
  const float toggleY = cardY0 + 2 * (cardH + cardGap) + 8.0F;
  const float toggleW = 200.0F;
  const float toggleH = 36.0F;

  {
    auto btn = makeHoverButton(instance, "pin", nullptr,
                               [this]() { kLog.info("tool pin toggle"); },
                               toggleW, toggleH);
    d.toolPinToggle = btn.get();
    d.toolPinToggle->setPosition(cardX0, toggleY);
    t->addChild(std::move(btn));
  }

  d.toolPinLabel = static_cast<Label*>(t->addChild(ui::label({.text = "Keep notch pinned on open",
                                                              .fontSize = 12.0F,
                                                              .color = ColorSpec{.fixed = kNotchText}})));
  d.toolPinLabel->setPosition(cardX0 + 44.0F, toggleY + 10.0F);

  {
    auto btn = makeHoverButton(instance, "device-floppy", nullptr,
                               [this]() { kLog.info("tool auto-save toggle"); },
                               toggleW, toggleH);
    d.toolAutoSaveToggle = btn.get();
    d.toolAutoSaveToggle->setPosition(cardX0 + cardW + cardGap, toggleY);
    t->addChild(std::move(btn));
  }

  d.toolAutoSaveLabel = static_cast<Label*>(t->addChild(ui::label({.text = "Auto-save captures to Shelf",
                                                                     .fontSize = 12.0F,
                                                                     .color = ColorSpec{.fixed = kNotchText}})));
  d.toolAutoSaveLabel->setPosition(cardX0 + cardW + cardGap + 44.0F, toggleY + 10.0F);
}

void Bar::scheduleNotchCollapse(BarInstance& instance) {
  instance.notchCollapseTimer.stop();
  instance.notchCollapseTimer.start(
      kNotchCollapseDelayMs,
      [inst = &instance, this] {
        if (inst == nullptr || inst->pointerInside || inst->surface == nullptr) {
          return;
        }
        animateNotchExpand(*inst, false);
      });
}

void Bar::animateNotchExpand(BarInstance& instance, bool expand) {
  if (expand && instance.notchProgress >= 1.0F) {
    instance.notchCollapseTimer.stop();
    return;
  }
  if (!expand && instance.notchProgress <= 0.0F) {
    return;
  }
  instance.notchCollapseTimer.stop();
  instance.animations.cancelForOwner(&instance);
  const float from = instance.notchProgress;
  const float to = expand ? 1.0F : 0.0F;
  if (expand) {
    instance.notchExpandStartedAt = std::chrono::steady_clock::now();
    kLog.info("notch expand: logical={}x{}", static_cast<std::uint32_t>(kNotchExpandedWidth),
              static_cast<std::uint32_t>(kNotchExpandedHeight));
    instance.surface->requestSize(static_cast<std::uint32_t>(kNotchExpandedWidth),
                                  static_cast<std::uint32_t>(kNotchExpandedHeight));
    instance.surface->setKeyboardInteractivity(LayerShellKeyboard::OnDemand);
  } else {
    instance.surface->setKeyboardInteractivity(LayerShellKeyboard::None);
  }
  instance.notchAnimationId = instance.animations.animate(
      from, to, static_cast<float>(kNotchSpringDurationMs.count()), Easing::Spring,
      [inst = &instance, this](float v) {
        inst->notchProgress = v;
        recomputeNotchGeometry(*inst);
        if (inst->surface != nullptr) {
          inst->surface->requestLayout();
          inst->surface->requestRedraw();
        }
      },
      [inst = &instance, this, expand] {
        if (expand) {
          inst->notchProgress = 1.0F;
        } else {
          inst->notchProgress = 0.0F;
          // Only shrink the surface once the collapse animation completes.
          if (inst->surface != nullptr) {
            inst->surface->requestSize(static_cast<std::uint32_t>(kNotchCollapsedWidth),
                                       static_cast<std::uint32_t>(kNotchCollapsedHeight));
          }
        }
        recomputeNotchGeometry(*inst);
        if (inst->surface != nullptr) {
          inst->surface->requestLayout();
          inst->surface->requestRedraw();
        }
      },
      &instance);
  recomputeNotchGeometry(instance);
  if (instance.surface != nullptr) {
    instance.surface->requestLayout();
    instance.surface->requestRedraw();
  }
}

void Bar::handleNotchDataDeviceEvent(
    wl_surface* surface, ShelfDragEvent type, wl_data_offer* offer, std::uint32_t serial, double /*sx*/, double /*sy*/
) {
  BarInstance* instance = nullptr;
  for (auto& inst : m_instances) {
    if (inst != nullptr && inst->isNotchMode && inst->surface != nullptr
        && inst->surface->wlSurface() == surface) {
      instance = inst.get();
      break;
    }
  }
  if (instance == nullptr) {
    return;
  }

  switch (type) {
    case ShelfDragEvent::DragEnter: {
      // Advertise that we accept text/uri-list (with the enter serial), set the copy action so
      // compositors (e.g. Niri) show a valid drop cursor over the layer surface, keep the offer for
      // the drop, and expand/pin the notch onto the Shelf tab so the drop target stays visible.
      if (offer != nullptr) {
        wl_data_offer_accept(offer, serial, "text/uri-list");
        wl_data_offer_set_actions(offer, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY,
                                  WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
        m_dragOffer = offer;
        m_dragSerial = serial;
      }
      setNotchActiveTab(*instance, 4);
      animateNotchExpand(*instance, true);
      instance->notchPinned = true;
      break;
    }
    case ShelfDragEvent::DragLeave:
      m_dragOffer = nullptr;
      instance->notchPinned = false;
      break;
    case ShelfDragEvent::DragMotion:
      // Re-accept on every motion so the drop cursor stays valid while hovering the notch surface.
      if (m_dragOffer != nullptr) {
        wl_data_offer_accept(m_dragOffer, m_dragSerial, "text/uri-list");
        wl_data_offer_set_actions(m_dragOffer, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY,
                                  WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
      }
      break;
    case ShelfDragEvent::DragDrop: {
      if (m_dragOffer == nullptr) {
        break;
      }
      int pipeFds[2] = {-1, -1};
      if (pipe(pipeFds) != 0) {
        m_dragOffer = nullptr;
        break;
      }
      // Request the URI list from the source app, close our write end immediately, and flush the
      // display so the source receives the receive() request without waiting on the main thread.
      wl_data_offer_receive(m_dragOffer, "text/uri-list", pipeFds[1]);
      close(pipeFds[1]);
      wl_display_flush(m_platform->wayland().display());

      // Finish and release the offer on the main thread right away so the source is not left
      // waiting and pointer input is never stuck after the drop.
      wl_data_offer* const dragOffer = m_dragOffer;
      m_dragOffer = nullptr;
      instance->notchPinned = false;
      wl_data_offer_finish(dragOffer);
      wl_data_offer_destroy(dragOffer);

      // Read the pipe on a background thread (never block the Wayland event loop), then stage the
      // files and flag a main-thread shelf refresh.
      std::weak_ptr<bool> guard = m_shelfAlive;
      std::thread([this, guard, readFd = pipeFds[0]]() mutable {
        if (auto g = guard.lock(); !g) {
          close(readFd);
          return;
        }
        // Non-blocking read with a 1s poll timeout so a misbehaving source cannot hang forever.
        const int flags = fcntl(readFd, F_GETFL, 0);
        if (flags >= 0) {
          fcntl(readFd, F_SETFL, flags | O_NONBLOCK);
        }
        std::string data;
        char buf[4096];
        bool done = false;
        while (!done) {
          struct pollfd pfd = {.fd = readFd, .events = POLLIN};
          const int pr = poll(&pfd, 1, 1000);
          if (pr <= 0) {
            done = true;
            break;
          }
          const ssize_t n = read(readFd, buf, sizeof(buf));
          if (n > 0) {
            data.append(buf, static_cast<std::size_t>(n));
          } else if (n == 0) {
            done = true;
          } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            done = true;
          }
        }
        close(readFd);

        // Percent-decode file:// URIs (e.g. "My%20File.txt" -> "My File.txt") before staging.
        auto percentDecode = [](std::string s) {
          std::string out;
          out.reserve(s.size());
          auto hex = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
          };
          for (std::size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '%' && i + 2 < s.size()) {
              const int a = hex(s[i + 1]);
              const int b = hex(s[i + 2]);
              if (a >= 0 && b >= 0) {
                out.push_back(static_cast<char>((a << 4) | b));
                i += 2;
                continue;
              }
            }
            out.push_back(s[i]);
          }
          return out;
        };

        std::vector<std::string> paths;
        std::size_t start = 0;
        while (start < data.size()) {
          const std::size_t nl = data.find('\n', start);
          std::string line = (nl == std::string::npos) ? data.substr(start) : data.substr(start, nl - start);
          while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) {
            line.pop_back();
          }
          if (line.rfind("file://", 0) == 0) {
            line = line.substr(7);
          }
          line = percentDecode(line);
          if (!line.empty()) {
            paths.push_back(std::move(line));
          }
          if (nl == std::string::npos) {
            break;
          }
          start = nl + 1;
        }

        std::error_code ecCopy;
        const std::filesystem::copy_options opts =
            std::filesystem::copy_options::recursive | std::filesystem::copy_options::overwrite_existing;
        for (const auto& path : paths) {
          std::filesystem::copy(path, m_shelfDir / std::filesystem::path(path).filename(), opts, ecCopy);
        }
        shelfScan();

        // Flag a main-thread refresh so the Shelf cards repaint cleanly off the event loop.
        DeferredCall::callLater([this] { m_shelfRefreshNeeded = true; });
      }).detach();
      break;
    }
  }
}

bool Bar::handleNotchPointerEvent(BarInstance& instance, const PointerEvent& event) {
  const float sx = static_cast<float>(event.sx);
  const float sy = static_cast<float>(event.sy);
  switch (event.type) {
  case PointerEvent::Type::Enter: {
    instance.pointerInside = true;
    instance.lastPointerSx = sx;
    instance.lastPointerSy = sy;
    instance.inputDispatcher.pointerEnter(sx, sy, event.serial);
    m_hoveredInstance = &instance;
    if (instance.notchCollapseTimer.active()) {
      instance.notchCollapseTimer.stop();
    }
    if (instance.barConfig.notchHoverExpand && instance.notchProgress < 1.0F) {
      animateNotchExpand(instance, true);
    }
    return true;
  }
  case PointerEvent::Type::Leave: {
    instance.pointerInside = false;
    instance.lastPointerSx = sx;
    instance.lastPointerSy = sy;
    instance.inputDispatcher.pointerLeave();
    if (m_hoveredInstance == &instance) {
      m_hoveredInstance = nullptr;
    }
    // Ignore leaves within the guard window after expansion starts: Niri's
    // Wayland buffer-resize wl_pointer::leave must not cancel a fresh expansion.
    const auto now = std::chrono::steady_clock::now();
    if (instance.notchExpandStartedAt.has_value()
        && now - *instance.notchExpandStartedAt < kNotchLeaveGuardMs) {
      return true;
    }
    // On Wayland Leave the reported cursor coords are stale (often still inside
    // the surface). Always schedule the collapse timer unless pinned or a popup
    // is open; Enter/Motion inside the notch cancel it before 250ms elapses.
    if (!instance.notchPinned && instance.attachedPopupCount == 0) {
      scheduleNotchCollapse(instance);
    }
    return true;
  }
  case PointerEvent::Type::Motion: {
    instance.lastPointerSx = sx;
    instance.lastPointerSy = sy;
    if (instance.pointerInside) {
      instance.inputDispatcher.pointerMotion(sx, sy, 0);
      // Pointer moved inside the notch: cancel any pending collapse timer.
      if (instance.notchCollapseTimer.active()) {
        instance.notchCollapseTimer.stop();
      }
    }
    return true;
  }
  case PointerEvent::Type::Button: {
    instance.lastPointerSx = sx;
    instance.lastPointerSy = sy;
    const bool consumed = instance.inputDispatcher.pointerButton(
        sx, sy, event.button, event.pressed, event.serial, event.time, event.touch);
    if (event.pressed && !consumed) {
      if (instance.notchProgress >= 1.0F) {
        // Expanded: surface-level press on empty space falls through so inner
        // buttons receive clicks normally.
        return false;
      }
      animateNotchExpand(instance, true);
      return true;
    }
    return consumed;
  }
  case PointerEvent::Type::Axis:
    // Clipboard tab: forward pointer axis events to the clipboard panel's
    // ScrollView via the input dispatcher so two-finger touchpad scrolling works.
    if (instance.notchActiveTab == 2 && m_clipboardPanel != nullptr &&
        sy >= kNotchContentY && sy <= kNotchContentY + kNotchContentH &&
        sx >= kNotchContentX && sx <= kNotchContentX + kNotchContentW) {
      return instance.inputDispatcher.pointerAxis(
          sx, sy, event.axis, event.axisSource, event.axisValue, event.axisDiscrete,
          event.axisValue120, event.axisLines, event.axisGestureSerial
      );
    }
    // Alerts tab: forward pointer wheel scrolling anywhere over the
    // notification list area, invalidating so updateNotchContent() re-renders.
    if (instance.notchActiveTab == 3 && m_notifications != nullptr &&
        sy >= kNotchContentY && sy <= kNotchContentY + kNotchContentH &&
        sx >= kNotchContentX && sx <= kNotchContentX + kNotchContentW) {
      auto& d = instance.notchDashboard;
      const int maxScroll = std::max(0, static_cast<int>(m_notifications->all().size()) - 3);
      if (event.axisValue > 0.0 && d.notificationsScrollIndex > 0) {
        d.notificationsScrollIndex--;
      } else if (event.axisValue < 0.0 && d.notificationsScrollIndex < maxScroll) {
        d.notificationsScrollIndex++;
      }
      d.notificationsSnapshotHash = "0"; // force immediate re-render
      return true;
    }
    // Shelf tab: forward horizontal pointer wheel scrolling anywhere over the
    // staged-file list area, invalidating so updateNotchShelf() re-renders.
    if (instance.notchActiveTab == 4 &&
        sy >= kNotchContentY && sy <= kNotchContentY + kNotchContentH &&
        sx >= kNotchContentX && sx <= kNotchContentX + kNotchContentW) {
      auto& d = instance.notchDashboard;
      if (event.axisValue > 0.0 && d.shelfScrollIndex > 0) {
        d.shelfScrollIndex--;
      } else if (event.axisValue < 0.0) {
        d.shelfScrollIndex++;
      }
      d.shelfSnapshotHash = "0"; // force immediate re-render
      return true;
    }
    // Notes tab: forward pointer axis events to the notes grid's ScrollView
    // via the input dispatcher so two-finger touchpad scrolling works.
    if (instance.notchActiveTab == 5 &&
        sy >= kNotchContentY + 52.0F && sy <= kNotchContentY + kNotchContentH &&
        sx >= kNotchContentX && sx <= kNotchContentX + kNotchContentW) {
      return instance.inputDispatcher.pointerAxis(
          sx, sy, event.axis, event.axisSource, event.axisValue, event.axisDiscrete,
          event.axisValue120, event.axisLines, event.axisGestureSerial
      );
    }
    // Search tab (7): forward pointer axis events to the search results ScrollView
    // so two-finger touchpad scrolling works through the app results list.
    if (instance.notchActiveTab == 7) {
      auto& d = instance.notchDashboard;
      if (d.searchResultsList != nullptr &&
          sy >= kNotchContentY + 46.0F && sy <= kNotchContentY + kNotchContentH &&
          sx >= kNotchContentX && sx <= kNotchContentX + kNotchContentW) {
        return instance.inputDispatcher.pointerAxis(
            sx, sy, event.axis, event.axisSource, event.axisValue, event.axisDiscrete,
            event.axisValue120, event.axisLines, event.axisGestureSerial
        );
      }
    }
    // Home tab Column 4: Bluetooth device list vertical scroll.
    if (instance.notchActiveTab == 0 && m_bluetooth != nullptr &&
        sy >= kNotchContentY && sy <= kNotchContentY + kNotchContentH &&
        sx >= kNotchContentX + 836.0F && sx <= kNotchContentX + 984.0F) {
      auto& d = instance.notchDashboard;
      const int devCount = static_cast<int>(m_bluetooth->devices().size());
      const int maxScroll = std::max(0, devCount - 4);
      if (event.axisValue > 0.0 && d.homeBtScrollIndex > 0) {
        d.homeBtScrollIndex--;
      } else if (event.axisValue < 0.0 && d.homeBtScrollIndex < maxScroll) {
        d.homeBtScrollIndex++;
      }
      return true;
    }
    // Sound tab: smooth vertical wheel scroll over the per-app stream rows area
    // (tab-relative y=78..200, i.e. global y=182..304) when more apps overflow
    // the clipped viewport. Uses a persistent float scroll offset so cards move
    // smoothly without being torn down mid-scroll.
    if (instance.notchActiveTab == 8 && m_audio != nullptr &&
        sy >= kNotchContentY + 78.0F && sy <= kNotchContentY + 200.0F &&
        sx >= kNotchContentX && sx <= kNotchContentX + kNotchContentW) {
      auto& d = instance.notchDashboard;
      // Compute total content height: each group = 1 header row + expanded instance rows.
      float totalContentH = 0.0F;
      const float rowStride = 52.0F;
      const float instH = 34.0F;
      const float instGap = 6.0F;
      const float headerBottomGap = 8.0F;
      for (const auto& gv : d.soundGroups) {
        totalContentH += rowStride; // header row
        if (!gv.collapsed) {
          totalContentH += headerBottomGap +
              static_cast<float>(gv.instanceRows.size()) * instH +
              static_cast<float>(gv.instanceRows.size() - 1) * instGap;
        }
      }
      const float viewportH = 122.0F;
      const float maxScrollY = std::max(0.0f, totalContentH - viewportH);
      if (event.axisValue > 0.0 && d.soundAppsScrollY > 0.0F) {
        d.soundAppsScrollY = std::max(0.0F, d.soundAppsScrollY - instH * 0.5F);
      } else if (event.axisValue < 0.0 && d.soundAppsScrollY < maxScrollY) {
        d.soundAppsScrollY = std::min(maxScrollY, d.soundAppsScrollY + instH * 0.5F);
      }
      layoutSoundGroups(instance, instance.surface->renderTarget().renderer());
      return true;
    }
    // Bluetooth tab: wheel scroll over right card (Unified Devices list).
    if (instance.notchActiveTab == 9 && m_bluetooth != nullptr &&
        sy >= kNotchContentY + 6.0F && sy <= kNotchContentY + 198.0F &&
        sx >= kNotchContentX + 368.0F && sx <= kNotchContentX + 968.0F) {
      auto& d = instance.notchDashboard;
      const float rowStride = 46.0F;
      const float viewportH = 140.0F;
      const int devCount = static_cast<int>(m_bluetooth->devices().size());
      const float maxScrollY = std::max(0.0f,
          static_cast<float>(devCount) * rowStride - viewportH);
      if (event.axisValue > 0.0 && d.btDevicesScrollY > 0.0F) {
        d.btDevicesScrollY = std::max(0.0F, d.btDevicesScrollY - rowStride * 0.5F);
      } else if (event.axisValue < 0.0 && d.btDevicesScrollY < maxScrollY) {
        d.btDevicesScrollY = std::min(maxScrollY, d.btDevicesScrollY + rowStride * 0.5F);
      }
      // Force immediate re-render with new scroll offset.
      return true;
    }
    // Calendar tab: forward pointer axis events to the reminders ScrollView's
    // input dispatcher so two-finger touchpad scrolling works.
    if (instance.notchActiveTab == 6 &&
        sy >= kNotchContentY && sy <= kNotchContentY + kNotchContentH &&
        sx >= kNotchContentX && sx <= kNotchContentX + kNotchContentW) {
      return instance.inputDispatcher.pointerAxis(
          sx, sy, event.axis, event.axisSource, event.axisValue, event.axisDiscrete,
          event.axisValue120, event.axisLines, event.axisGestureSerial
      );
    }
    return false;
  }
  return false;
}

void Bar::updateWidgets(BarInstance& instance) {
  // Notch mode renders no widgets; skip updates so unattached widgets never
  // dereference null containers.
  if (instance.isNotchMode) {
    return;
  }
  if (m_renderContext == nullptr || instance.surface == nullptr) {
    return;
  }
  Renderer& renderer = instance.surface->renderTarget().renderer();

  const auto w = static_cast<float>(instance.surface->width());
  const auto h = static_cast<float>(instance.surface->height());
  const auto padding = static_cast<float>(instance.barConfig.padding);
  const bool isVertical = (instance.barConfig.position == "left" || instance.barConfig.position == "right");
  const auto& shadowConfig = m_config->config().shell.shadow;
  const float innerSurfaceExtension = barInnerSurfaceExtension(instance.barConfig, shadowConfig, w, h);
  const auto barVisual = computeBarVisualGeometry(instance.barConfig, shadowConfig, w, h, innerSurfaceExtension);
  const float barAreaW = barVisual.width;
  const float barAreaH = barVisual.height;

  auto updateSection = [&](std::vector<std::unique_ptr<Widget>>& widgets) {
    for (auto& widget : widgets) {
      if (widget->root() == nullptr) {
        continue;
      }
      widget->update(renderer);
      widget->layout(renderer, barAreaW, barAreaH);
    }
  };

  updateSection(instance.startWidgets);
  updateSection(instance.centerWidgets);
  updateSection(instance.endWidgets);
  layoutBarSections(instance, renderer, barAreaW, barAreaH, padding, isVertical);
  if (instance.barConfig.deadZone.clickThrough) {
    syncBarAutoHideInputRegion(instance);
  }
}

void Bar::prepareFrame(BarInstance& instance, bool needsUpdate, bool needsLayout) {
  if (m_renderContext == nullptr || instance.surface == nullptr) {
    return;
  }

  m_renderContext->makeCurrent(instance.surface->renderTarget());
  Renderer& renderer = instance.surface->renderTarget().renderer();

  if (instance.isNotchMode) {
    // The notch owns its geometry; widget update/layout never apply to it.
    // Live BarServices values (clock, battery, media, weather, ...) are refreshed
    // every frame so the Home / Music tabs stay animated during the spring.
    // The dashboard is laid out every frame so that text/glyph nodes keep their
    // measured (non-zero) bounds as live values change.
    {
      UiPhaseScope layoutPhase(UiPhase::Layout);
      updateNotchContent(instance);
      layoutNotchContent(instance, renderer);
    }
    return;
  }

  if (needsUpdate) {
    UiPhaseScope updatePhase(UiPhase::Update);
    updateWidgets(instance);
    return;
  }

  if (!needsLayout) {
    return;
  }

  const auto w = static_cast<float>(instance.surface->width());
  const auto h = static_cast<float>(instance.surface->height());
  const auto padding = static_cast<float>(instance.barConfig.padding);
  const bool isVertical = (instance.barConfig.position == "left" || instance.barConfig.position == "right");
  const auto& shadowConfig = m_config->config().shell.shadow;
  const float innerSurfaceExtension = barInnerSurfaceExtension(instance.barConfig, shadowConfig, w, h);
  const auto barVisual = computeBarVisualGeometry(instance.barConfig, shadowConfig, w, h, innerSurfaceExtension);
  const float barAreaW = barVisual.width;
  const float barAreaH = barVisual.height;

  {
    UiPhaseScope layoutPhase(UiPhase::Layout);
    for (auto& widget : instance.startWidgets) {
      widget->layout(renderer, barAreaW, barAreaH);
    }
    for (auto& widget : instance.centerWidgets) {
      widget->layout(renderer, barAreaW, barAreaH);
    }
    for (auto& widget : instance.endWidgets) {
      widget->layout(renderer, barAreaW, barAreaH);
    }
    layoutBarSections(instance, renderer, barAreaW, barAreaH, padding, isVertical);
  }
  // Click-through input follows the widgets, which move whenever a widget resizes.
  if (instance.barConfig.deadZone.clickThrough) {
    syncBarAutoHideInputRegion(instance);
  }
}

bool Bar::onPointerEvent(const PointerEvent& event) {
  bool consumed = false;
  BarInstance* targetInstance = nullptr;
  if (event.surface != nullptr) {
    targetInstance = instanceForSurface(event.surface);
  } else {
    targetInstance = m_hoveredInstance;
  }

  auto routeWidgetPopups = [&](BarInstance& instance) {
    auto routeGroup = [&](std::vector<std::unique_ptr<Widget>>& widgets) {
      for (auto& widget : widgets) {
        if (widget != nullptr && widget->onPointerEvent(event)) {
          return true;
        }
      }
      return false;
    };
    return routeGroup(instance.startWidgets) || routeGroup(instance.centerWidgets) || routeGroup(instance.endWidgets);
  };
  if (targetInstance != nullptr) {
    if (!instanceAcceptsPointerInput(*targetInstance)) {
      clearInstancePointerState(*targetInstance);
      return false;
    }
    if (routeWidgetPopups(*targetInstance)) {
      return true;
    }
    if (targetInstance->isNotchMode) {
      return handleNotchPointerEvent(*targetInstance, event);
    }
  } else {
    for (const auto& instance : m_instances) {
      if (instance != nullptr && instanceAcceptsPointerInput(*instance) && routeWidgetPopups(*instance)) {
        return true;
      }
    }
  }

  if (targetInstance != nullptr && targetInstance->attachedPopupCount > 0) {
    switch (event.type) {
    case PointerEvent::Type::Enter:
      m_hoveredInstance = targetInstance;
      targetInstance->pointerInside = true;
      break;
    case PointerEvent::Type::Leave:
      targetInstance->pointerInside = false;
      if (m_hoveredInstance == targetInstance) {
        m_hoveredInstance = nullptr;
      }
      break;
    case PointerEvent::Type::Motion:
    case PointerEvent::Type::Button:
    case PointerEvent::Type::Axis:
      if (event.type == PointerEvent::Type::Button && event.button == BTN_RIGHT && event.pressed) {
        const auto sx = static_cast<float>(event.sx);
        const auto sy = static_cast<float>(event.sy);
        if (!handleBarDeadZoneButton(*targetInstance, sx, sy, event.button, m_platform, m_actionDispatcher)) {
          openPanelAtBarPointer(
              *targetInstance, sx, sy, m_platform, targetInstance->barConfig.name, "control-center", "home", true
          );
        }
        return true;
      }
      break;
    }
    return false;
  }

  switch (event.type) {
  case PointerEvent::Type::Enter: {
    auto it = m_surfaceMap.find(event.surface);
    if (it == m_surfaceMap.end()) {
      break;
    }
    m_hoveredInstance = it->second;
    BarInstance* const entered = m_hoveredInstance;
    entered->lastPointerSx = static_cast<float>(event.sx);
    entered->lastPointerSy = static_cast<float>(event.sy);
    entered->pointerInside = true;
    entered->inputDispatcher.pointerEnter(static_cast<float>(event.sx), static_cast<float>(event.sy), event.serial);
    // pointerEnter can re-enter the Wayland event loop (tooltip popup work),
    // which may clear or change m_hoveredInstance before we dereference it.
    if (m_hoveredInstance != entered) {
      break;
    }
    if (barSupportsSlideBehavior(m_hoveredInstance->barConfig) && m_hoveredInstance->sceneRoot != nullptr) {
      revealAutoHideBar(*m_hoveredInstance);
    }
    break;
  }
  case PointerEvent::Type::Leave: {
    if (m_hoveredInstance != nullptr) {
      m_hoveredInstance->pointerInside = false;
      m_hoveredInstance->inputDispatcher.pointerLeave();
      updateAccordionExpansion(*m_hoveredInstance, nullptr);
      updateWidgetPeek(*m_hoveredInstance, nullptr);
      const bool suppressAutoHide =
          (m_autoHideSuppressionCallback != nullptr) ? m_autoHideSuppressionCallback(*m_hoveredInstance) : false;
      if (barPointerHideAllowed(*m_hoveredInstance) && !suppressAutoHide) {
        startHideFadeOut(*m_hoveredInstance);
      }
      m_hoveredInstance = nullptr;
    }
    break;
  }
  case PointerEvent::Type::Motion: {
    if (m_hoveredInstance == nullptr) {
      break;
    }
    BarInstance* const hovered = m_hoveredInstance;
    hovered->lastPointerSx = static_cast<float>(event.sx);
    hovered->lastPointerSy = static_cast<float>(event.sy);
    hovered->inputDispatcher.pointerMotion(static_cast<float>(event.sx), static_cast<float>(event.sy), 0);
    // pointerMotion can re-enter the Wayland event loop (tooltip popup work),
    // which may clear or change m_hoveredInstance before we dereference it.
    if (m_hoveredInstance != hovered) {
      break;
    }
    updateAccordionExpansion(*hovered, hovered->inputDispatcher.hoveredArea());
    break;
  }
  case PointerEvent::Type::Button: {
    if (m_hoveredInstance == nullptr) {
      break;
    }
    m_hoveredInstance->lastPointerSx = static_cast<float>(event.sx);
    m_hoveredInstance->lastPointerSy = static_cast<float>(event.sy);
    const auto sx = static_cast<float>(event.sx);
    const auto sy = static_cast<float>(event.sy);
    bool pressed = event.pressed;
    consumed = m_hoveredInstance->inputDispatcher.pointerButton(
        sx, sy, event.button, pressed, event.serial, event.time, event.touch
    );
    if (pressed
        && !consumed
        && handleBarDeadZoneButton(*m_hoveredInstance, sx, sy, event.button, m_platform, m_actionDispatcher)) {
      consumed = true;
    }

    break;
  }
  case PointerEvent::Type::Axis: {
    if (m_hoveredInstance == nullptr) {
      break;
    }
    m_hoveredInstance->lastPointerSx = static_cast<float>(event.sx);
    m_hoveredInstance->lastPointerSy = static_cast<float>(event.sy);
    const auto sx = static_cast<float>(event.sx);
    const auto sy = static_cast<float>(event.sy);
    const bool axisConsumed = m_hoveredInstance->inputDispatcher.pointerAxis(
        sx, sy, event.axis, event.axisSource, event.axisValue, event.axisDiscrete, event.axisValue120, event.axisLines,
        event.axisGestureSerial
    );
    if (!axisConsumed) {
      handleBarDeadZoneAxis(*m_hoveredInstance, sx, sy, event, m_platform, m_actionDispatcher);
    }
    break;
  }
  }

  // Trigger redraw if any widget changed visual state
  if (m_hoveredInstance != nullptr
      && m_hoveredInstance->sceneRoot != nullptr
      && (m_hoveredInstance->sceneRoot->paintDirty() || m_hoveredInstance->sceneRoot->layoutDirty())) {
    if (m_hoveredInstance->sceneRoot->layoutDirty()) {
      m_hoveredInstance->surface->requestLayout();
    } else {
      m_hoveredInstance->surface->requestRedraw();
    }
  }

  return consumed;
}

bool Bar::onKeyboardEvent(const KeyboardEvent& event) {
  // Forward wl_keyboard events to the focused notched-bar text input (calendar reminder or notes
  // quick input) so typing + Enter works from the expanded bar surface, mirroring ClipboardPanel.
  wl_surface* const kbSurface = m_platform->wayland().lastKeyboardSurface();
  BarInstance* const inst = instanceForSurface(kbSurface);
  if (inst == nullptr || inst->surface == nullptr || !inst->isNotchMode) {
    return false;
  }
  InputArea* const focused = inst->inputDispatcher.focusedArea();
  if (focused == nullptr || focused->textInputClient() == nullptr) {
    return false;
  }
  inst->inputDispatcher.keyEvent(event.sym, event.utf32, event.modifiers, event.pressed, event.preedit);
  return true;
}

BarInstance* Bar::instanceForSurface(wl_surface* surface) const noexcept {
  if (surface == nullptr) {
    return nullptr;
  }
  const auto it = m_surfaceMap.find(surface);
  return it != m_surfaceMap.end() ? it->second : nullptr;
}

BarInstance* Bar::instanceForOutput(wl_output* output) const noexcept { return instanceForBar(output, {}); }

BarInstance* Bar::instanceForBar(wl_output* output, std::string_view barName) const noexcept {
  if (output == nullptr) {
    return nullptr;
  }

  for (const auto& instance : m_instances) {
    if (instance == nullptr || instance->output != output || instance->surface == nullptr) {
      continue;
    }
    if (barName.empty() || instance->barConfig.name == barName) {
      return instance.get();
    }
  }
  return nullptr;
}

std::optional<std::string> Bar::collectBarIpcInstances(
    std::optional<std::string> barName, std::optional<std::string> monitorSelector,
    std::vector<BarInstance*>& instancesOut
) {
  instancesOut.clear();

  if (m_config == nullptr) {
    return "error: config service not initialized\n";
  }

  if (barName.has_value()) {
    const bool knownBar = std::ranges::contains(m_config->config().bars, *barName, &BarConfig::name);
    if (!knownBar) {
      if (!monitorSelector.has_value()) {
        monitorSelector = std::move(barName);
        barName = std::nullopt;
      } else {
        std::vector<std::string> knownBars;
        knownBars.reserve(m_config->config().bars.size());
        for (const auto& bar : m_config->config().bars) {
          knownBars.push_back(bar.name);
        }
        const std::string suffix =
            knownBars.empty() ? std::string() : std::string("; known: ") + StringUtils::join(knownBars, ", ");
        return "error: unknown bar \"" + std::string(*barName) + "\"" + suffix + "\n";
      }
    }
  }

  const auto matchesBar = [&](const BarInstance& instance) {
    return !barName.has_value() || instance.barConfig.name == *barName;
  };

  if (!monitorSelector.has_value()) {
    for (const auto& instance : m_instances) {
      if (instance != nullptr && matchesBar(*instance)) {
        instancesOut.push_back(instance.get());
      }
    }
    if (instancesOut.empty()) {
      if (barName.has_value()) {
        return "error: no instances matched bar \"" + std::string(*barName) + "\"\n";
      }
      return "error: no bar instances are active\n";
    }
    return std::nullopt;
  }

  if (m_platform == nullptr) {
    return "error: bar service not initialized\n";
  }

  const std::string selector(*monitorSelector);
  std::vector<std::string> outputMatches;
  std::vector<std::string> knownOutputs;
  for (const auto& output : m_platform->outputs()) {
    if (output.connectorName.empty()) {
      continue;
    }
    knownOutputs.push_back(output.connectorName);
    if (outputMatchesSelector(selector, output)) {
      outputMatches.push_back(output.connectorName);
    }
  }

  std::ranges::sort(knownOutputs);
  knownOutputs.erase(std::ranges::unique(knownOutputs).begin(), knownOutputs.end());
  std::ranges::sort(outputMatches);
  outputMatches.erase(std::ranges::unique(outputMatches).begin(), outputMatches.end());

  if (outputMatches.empty()) {
    std::string error = "error: unknown monitor selector \"" + selector + "\"";
    if (!knownOutputs.empty()) {
      error += " (available: " + StringUtils::join(knownOutputs, ", ") + ")";
    }
    error += '\n';
    return error;
  }
  if (outputMatches.size() > 1) {
    return "error: monitor selector \""
        + selector
        + "\" matched multiple outputs: "
        + StringUtils::join(outputMatches, ", ")
        + "\n";
  }

  for (const auto& instance : m_instances) {
    if (instance == nullptr || instance->output == nullptr || !matchesBar(*instance)) {
      continue;
    }
    const auto it = std::find_if(
        m_platform->outputs().begin(), m_platform->outputs().end(),
        [&instance](const WaylandOutput& output) { return output.output == instance->output; }
    );
    if (it != m_platform->outputs().end() && it->connectorName == outputMatches.front()) {
      instancesOut.push_back(instance.get());
    }
  }

  if (instancesOut.empty()) {
    std::string error = "error: no instances matched";
    if (barName.has_value()) {
      error += " bar \"" + std::string(*barName) + "\"";
    }
    error += " on \"" + outputMatches.front() + "\"\n";
    return error;
  }

  return std::nullopt;
}

namespace {

  std::optional<std::string> parseBarVisibilityIpcArgs(
      std::string_view command, std::string_view args, std::optional<std::string>& barName,
      std::optional<std::string>& monitorSelector
  ) {
    const auto parts = noctalia::ipc::splitWords(args);
    if (parts.size() > 2) {
      return "error: usage: " + std::string(command) + " [bar-name] [monitor-selector]\n";
    }
    barName = std::nullopt;
    monitorSelector = std::nullopt;
    if (!parts.empty() && !parts[0].empty()) {
      barName = parts[0];
    }
    if (parts.size() >= 2 && !parts[1].empty()) {
      monitorSelector = parts[1];
    }
    return std::nullopt;
  }

} // namespace

std::string Bar::showBarIpc(std::string_view args) {
  std::optional<std::string> barName;
  std::optional<std::string> monitorSelector;
  if (const auto parseError = parseBarVisibilityIpcArgs("bar-show", args, barName, monitorSelector)) {
    return *parseError;
  }

  std::vector<BarInstance*> targets;
  if (const auto collectError = collectBarIpcInstances(barName, monitorSelector, targets)) {
    return *collectError;
  }

  for (BarInstance* instance : targets) {
    instance->ipcLayoutReleased = false;
    setInstanceIpcVisible(*instance, true);
    syncBarSurfaceChrome(*instance);
  }
  return "ok\n";
}

std::string Bar::hideBarIpc(std::string_view args) {
  std::optional<std::string> barName;
  std::optional<std::string> monitorSelector;
  if (const auto parseError = parseBarVisibilityIpcArgs("bar-hide", args, barName, monitorSelector)) {
    return *parseError;
  }

  std::vector<BarInstance*> targets;
  if (const auto collectError = collectBarIpcInstances(barName, monitorSelector, targets)) {
    return *collectError;
  }

  for (BarInstance* instance : targets) {
    if (!barSupportsSlideBehavior(instance->barConfig)) {
      instance->ipcLayoutReleased = true;
    }
    setInstanceIpcVisible(*instance, false);
    syncBarSurfaceChrome(*instance);
  }
  return "ok\n";
}

std::string Bar::toggleBarIpc(std::string_view args) {
  std::optional<std::string> barName;
  std::optional<std::string> monitorSelector;
  if (const auto parseError = parseBarVisibilityIpcArgs("bar-toggle", args, barName, monitorSelector)) {
    return *parseError;
  }

  std::vector<BarInstance*> targets;
  if (const auto collectError = collectBarIpcInstances(barName, monitorSelector, targets)) {
    return *collectError;
  }

  const bool anyEffectivelyVisible = std::ranges::any_of(targets, [this](const BarInstance* instance) {
    return instance != nullptr && instanceEffectivelyVisible(*instance);
  });

  if (anyEffectivelyVisible) {
    for (BarInstance* instance : targets) {
      if (!barSupportsSlideBehavior(instance->barConfig)) {
        instance->ipcLayoutReleased = true;
      }
      setInstanceIpcVisible(*instance, false);
      syncBarSurfaceChrome(*instance);
    }
    return "ok\n";
  }

  for (BarInstance* instance : targets) {
    instance->ipcLayoutReleased = false;
    setInstanceIpcVisible(*instance, true);
    syncBarSurfaceChrome(*instance);
  }
  return "ok\n";
}

std::string Bar::toggleBarReserveSpaceIpc(std::string_view args) {
  std::optional<std::string> barName;
  std::optional<std::string> monitorSelector;
  if (const auto parseError = parseBarVisibilityIpcArgs("bar-reserve-toggle", args, barName, monitorSelector)) {
    return *parseError;
  }

  std::vector<BarInstance*> targets;
  if (const auto collectError = collectBarIpcInstances(barName, monitorSelector, targets)) {
    return *collectError;
  }

  for (BarInstance* instance : targets) {
    if (instance != nullptr) {
      instance->barConfig.reserveSpace = !instance->barConfig.reserveSpace;
      syncBarExclusiveZone(*instance);
    }
  }
  return "ok\n";
}

std::string Bar::setBarAutoHideIpc(std::string_view args) {
  if (m_config == nullptr) {
    return "error: config service not initialized\n";
  }

  const auto parts = noctalia::ipc::splitWords(args);
  if (parts.empty() || parts.size() > 3) {
    return "error: usage: bar-auto-hide-set <on|off|smart|true|false|1|0> [bar-name] [monitor-selector]\n";
  }

  const std::string& value = parts[0];
  bool enabled = false;
  bool smart = false;
  if (value == "on" || value == "true" || value == "1") {
    enabled = true;
  } else if (value == "off" || value == "false" || value == "0") {
    enabled = false;
  } else if (value == "smart") {
    smart = true;
  } else {
    return "error: invalid value (use on/off/smart, true/false, 1/0)\n";
  }

  std::optional<std::string> barName;
  std::optional<std::string> monitorSelector;
  if (parts.size() >= 2 && !parts[1].empty()) {
    barName = parts[1];
  }
  if (parts.size() >= 3 && !parts[2].empty()) {
    monitorSelector = parts[2];
  }

  std::vector<BarInstance*> targets;
  if (const auto collectError = collectBarIpcInstances(barName, monitorSelector, targets)) {
    return *collectError;
  }

  auto applyTransientAutoHide = [this, enabled, smart](BarInstance& instance) {
    auto applySurfaceSpec = [this](BarInstance& inst) {
      if (inst.surface == nullptr) {
        return;
      }
      const auto spec = computeBarSurfaceSpec(inst.barConfig, m_config->config().shell.shadow);
      inst.surface->setMargins(spec.marginTop, spec.marginRight, spec.marginBottom, spec.marginLeft);
      inst.surface->requestSize(spec.surfaceWidth, spec.surfaceHeight);
    };

    instance.ipcLayoutReleased = false;
    instance.autoHideDisablePending = false;
    instance.autoHideDelayTimer.stop();
    instance.animations.cancelForOwner(instance.slideRoot);

    instance.barConfig.autoHide = enabled;
    instance.barConfig.smartAutoHide = smart;

    if (enabled || smart) {
      applySurfaceSpec(instance);
      if (instance.slideRoot != nullptr) {
        instance.slideRoot->setOpacity(1.0F);
      }
      const bool suppressAutoHide =
          (m_autoHideSuppressionCallback != nullptr) ? m_autoHideSuppressionCallback(instance) : false;
      if (instance.pointerInside || instance.attachedPopupCount > 0 || suppressAutoHide) {
        revealAutoHideBar(instance);
      } else {
        startHideFadeOut(instance, true);
      }
      return;
    }

    if (instance.barConfig.autoHide && instance.hideOpacity < 0.999F) {
      const float current = instance.hideOpacity;
      instance.autoHideDisablePending = true;
      instance.animations.animate(
          current, 1.0F, Style::animNormal, Easing::EaseOutCubic,
          [this, inst = &instance](float v) {
            inst->hideOpacity = v;
            syncBarSlideLayerTransform(*inst);
            syncBarSurfaceChrome(*inst);
          },
          [this, inst = &instance, applySurfaceSpec] {
            inst->autoHideDisablePending = false;
            inst->barConfig.autoHide = false;
            applySurfaceSpec(*inst);
            syncBarSlideLayerTransform(*inst);
            syncBarAutoHideInputRegion(*inst);
            syncBarSurfaceChrome(*inst);
            if (inst->surface != nullptr) {
              inst->surface->requestRedraw();
            }
          },
          instance.slideRoot
      );
      if (instance.surface != nullptr) {
        instance.surface->requestRedraw();
      }
      return;
    }

    instance.barConfig.autoHide = false;
    instance.autoHideDisablePending = false;
    instance.hideOpacity = 1.0F;
    if (instance.slideRoot != nullptr) {
      instance.slideRoot->setOpacity(1.0F);
    }
    applySurfaceSpec(instance);
    syncBarSlideLayerTransform(instance);
    syncBarAutoHideInputRegion(instance);
    syncBarSurfaceChrome(instance);
    if (instance.surface != nullptr) {
      instance.surface->requestRedraw();
    }
  };

  for (BarInstance* instance : targets) {
    applyTransientAutoHide(*instance);
  }
  return "ok\n";
}

std::string Bar::setBarLayerIpc(std::string_view args) {
  const auto parts = noctalia::ipc::splitWords(args);
  if (parts.empty() || parts.size() > 3) {
    return "error: usage: bar-layer-set <top|overlay> [bar-name] [monitor-selector]\n";
  }

  const std::string& layer = parts[0];
  if (layer != "top" && layer != "overlay") {
    return "error: invalid layer (use top or overlay)\n";
  }

  std::optional<std::string> barName;
  std::optional<std::string> monitorSelector;
  if (parts.size() >= 2 && !parts[1].empty()) {
    barName = parts[1];
  }
  if (parts.size() >= 3 && !parts[2].empty()) {
    monitorSelector = parts[2];
  }

  std::vector<BarInstance*> targets;
  if (const auto collectError = collectBarIpcInstances(barName, monitorSelector, targets)) {
    return *collectError;
  }

  const LayerShellLayer shellLayer = layerShellLayerFromConfig(layer);
  for (BarInstance* instance : targets) {
    if (instance == nullptr || instance->surface == nullptr) {
      continue;
    }
    instance->surface->setLayer(shellLayer);
    instance->barConfig.layer = layer;
  }

  return "ok\n";
}

TaskbarWidget* Bar::findTaskbarWidget(const IpcInvocationContext& context) const {
  const auto findIn = [&context](const std::vector<std::unique_ptr<Widget>>& widgets) -> TaskbarWidget* {
    for (const auto& widget : widgets) {
      if (widget->configName() != context.widgetName) {
        continue;
      }
      if (auto* taskbar = dynamic_cast<TaskbarWidget*>(widget.get()); taskbar != nullptr) {
        return taskbar;
      }
    }
    return nullptr;
  };

  for (const auto& instance : m_instances) {
    if (instance->barConfig.name != context.barName || instance->output != context.output) {
      continue;
    }
    for (const auto* section : {&instance->startWidgets, &instance->centerWidgets, &instance->endWidgets}) {
      if (auto* taskbar = findIn(*section); taskbar != nullptr) {
        return taskbar;
      }
    }
  }
  return nullptr;
}

void Bar::registerIpc(IpcService& ipc) {
  // Widget gesture actions dispatch through the same registry.
  m_actionDispatcher.setIpcService(&ipc);

  ipc.bindCycle(noctalia::cli::msg::taskbarCycle, [this, &ipc](const std::string& args) -> std::string {
    const auto parts = noctalia::ipc::splitWords(args);
    if (parts.size() != 1 || (parts[0] != "next" && parts[0] != "prev")) {
      return "error: taskbar-cycle requires <next|prev>\n";
    }
    // Order comes from the taskbar's own model (pins, grouping, per-monitor filter), so the
    // target is a widget instance rather than a global window list.
    const auto& context = ipc.invocationContext();
    if (!context.has_value() || context->widgetName.empty()) {
      return "error: taskbar-cycle must be invoked from a taskbar widget gesture\n";
    }
    auto* taskbar = findTaskbarWidget(*context);
    if (taskbar == nullptr) {
      return "error: no taskbar widget named '" + context->widgetName + "' on bar '" + context->barName + "'\n";
    }
    taskbar->cycleAdjacent(parts[0] == "next" ? 1 : -1);
    return "ok\n";
  });

  ipc.bind(noctalia::cli::msg::barShow, [this](const std::string& args) -> std::string { return showBarIpc(args); });

  ipc.bind(noctalia::cli::msg::barHide, [this](const std::string& args) -> std::string { return hideBarIpc(args); });

  ipc.bind(noctalia::cli::msg::barToggle, [this](const std::string& args) -> std::string {
    return toggleBarIpc(args);
  });

  ipc.bind(noctalia::cli::msg::barReserveToggle, [this](const std::string& args) -> std::string {
    return toggleBarReserveSpaceIpc(args);
  });

  ipc.bind(noctalia::cli::msg::barAutoHideSet, [this](const std::string& args) -> std::string {
    return setBarAutoHideIpc(args);
  });

  ipc.bind(noctalia::cli::msg::barLayerSet, [this](const std::string& args) -> std::string {
    return setBarLayerIpc(args);
  });
}
