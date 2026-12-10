#pragma once

#include "config/config_service.h"
#include "core/timer_manager.h"
#include "render/animation/animation_manager.h"
#include "render/scene/input_area.h"
#include "render/scene/input_dispatcher.h"
#include "render/scene/node.h"
#include "shell/bar/widget.h"
#include "shell/panel/attached_panel_context.h"
#include "shell/wayland/layer_surface.h"
#include "system/icon_resolver.h"
#include "ui/signal.h"
#include "ui/controls/scroll_view.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

class Box;
class Flex;
class Node;
class Glyph;
class Label;
class Button;
class Slider;
class ProgressBar;
class Toggle;
class ScrollView;
class Input;
class ScrollViewState;
class Image;
class VirtualGridView;
class VirtualGridAdapter;

struct BarCapsuleRun {
  Node* shell = nullptr;
  Box* bg = nullptr;
  Flex* container = nullptr;
  Node* content = nullptr;
  WidgetBarCapsuleSpec spec{};
  float contentScale = 1.0F;
  // Capsule geometry can exist without a painted fill or border.
  bool hasPaintedCapsuleBackground = false;
  std::vector<Widget*> widgets;
  // Hover highlight overlays, parallel to `widgets` for group runs; one shared box for single runs.
  std::vector<Box*> hoverBoxes;
  bool accordion = false;
  // Unfold animation time in milliseconds. Always overwritten from the group's accordion_duration
  // setting (default kBarRevealDurationMs) when the run is built.
  float accordionDurationMs = static_cast<float>(kBarRevealDurationMs);
  // Hover time in milliseconds before unfolding starts (expand only; collapse is immediate).
  float accordionDelayMs = static_cast<float>(kBarRevealDelayMs);
  // Pending delayed expand; cancelled when the pointer leaves, the state resolves, or the run dies.
  Timer accordionDelayTimer;
  // Clips accordion members to the reveal window (inside the capsule padding).
  Node* accordionClip = nullptr;
  BarAccordionDirection accordionDirection = BarAccordionDirection::End;
  // Index into `widgets` (visual order) of the always-visible member (config members[0]).
  std::size_t accordionVisibleIndex = 0;
  bool accordionExpanded = false;
  float accordionProgress = 0.0F; // 0 = collapsed, 1 = fully expanded
};

// A single clipboard history entry rendered by the notch, tagged by its CopyQ
// format type so image clips (photo badge) differ from text clips (glyph badge).
struct ClipboardItem {
  std::string text;
  bool isImage = false;
};

// ---------------------------------------------------------------------------
// Dynamic notch dashboard state (phase 2). Holds non-owning handles into the
// notchExpandedRoot scene graph so live values can be refreshed every frame
// without rebuilding the scene.
// ---------------------------------------------------------------------------
struct NotchDashboard {
  // Tab root containers (indexed by notchActiveTab, 0..12).
  // 0..5 = Home, Music, Clipboard, Alerts, Shelf, Notes (top row).
  // 6..12 = Calendar, Search, Sound, Bluetooth, System, Snippets, Tools (utility row).
  Node* tabs[13] = {};
  // The active-tab pill behind each nav tab (52x52, radius 12).
  Box* tabPills[13] = {};
  // Hover pill behind each nav tab (animated #222225 on hover).
  Box* tabHoverPills[13] = {};
  // Nav tab glyphs / labels.
  Glyph* tabGlyphs[13] = {};
  Label* tabLabels[13] = {};

  // Top header row (y=14, h=54).
  Node* headerRoot = nullptr;
  Node* utilRoot = nullptr;
  Label* headerClock = nullptr;
  Label* headerDate = nullptr;
  Label* headerBatteryPct = nullptr;
  Glyph* headerBatteryGlyph = nullptr;
  Box* headerActionCapsule = nullptr; // #141416 pill, radius 20, 5 action buttons
  Glyph* headerActionButtons[5] = {}; // bolt, color-picker, pin, external-link, settings
  Box* headerActionActivePills[5] = {}; // active-state pill behind each header action button
  InputArea* headerActionAreas[5] = {}; // clickable hit area for each header action button
  bool notchCaffeineActive = false;   // caffeine/idle inhibitor active state
  bool notchEditMode = false;         // edit layout mode active state

  // Quick-utility sub-row (y=74, h=38).
  std::size_t notchActiveUtility = 1; // Search active by default
  Box* utilPills[7] = {}; // #222225 pill behind each utility button
  Glyph* utilGlyphs[7] = {};

  // Tab 0 — Home
  Flex* notchHomeRow = nullptr; // Flex row holding the 4 Home card columns
  Label* homeTime = nullptr;
  Label* homeDate = nullptr;
  Label* homeWeatherTemp = nullptr;
  Label* homeWeatherCondition = nullptr;
  Label* homeWeatherHighLow = nullptr;
  Label* homeWeatherLocation = nullptr;
  Glyph* homeWeatherGlyph = nullptr;
  Image* homeAlbumArt = nullptr;
  Label* homeMediaTitle = nullptr;
  Label* homeMediaArtist = nullptr;
  ProgressBar* homeMediaProgress = nullptr;
  Box* homeProgressDots[18] = {}; // 18-dot progress track
  Glyph* homeMediaPrev = nullptr;
  Glyph* homeMediaPlayPause = nullptr;
  Glyph* homeMediaNext = nullptr;
  Slider* homeMediaVolume = nullptr;
  Label* homeMediaVolumePct = nullptr;
  Label* homeMediaAlbum = nullptr;   // "Album · Track" line in Column 2
  Glyph* homeMediaVolIcon = nullptr; // volume-2 glyph in Column 2 volume row
  // Tab 0 — Home Column 2 idle state ("Nothing Playing")
  Node* homeIdleGroup = nullptr; // idle group node (disc glyph + text) in Column 2
  Glyph* homeIdleGlyph = nullptr; // 48px disc glyph
  Label* homeIdleTitle = nullptr; // "Nothing Playing"
  Label* homeIdleSubtitle = nullptr; // "Idle"
  bool homeMediaIdle = false; // current idle state for Column 2
  Slider* homeVolumeSlider = nullptr;
  Label* homeVolumePct = nullptr;
  Glyph* homeVolumeGlyph = nullptr;
  Glyph* homeVolumeMuteGlyph = nullptr; // Column 3 output mute toggle glyph
  Label* homeSink = nullptr;
  Box* homeSinkPill = nullptr; // Column 3 sink pill (anchor for the audio output dropdown)
  Glyph* homeSinkChevronGlyph = nullptr; // dots-vertical on sink pill
  Slider* homeMicSlider = nullptr; // Column 3 microphone volume slider
  Label* homeMicPct = nullptr; // Column 3 microphone percentage
  Glyph* homeMicMuteGlyph = nullptr; // Column 3 mic mute toggle glyph
  Box* homeSourcePill = nullptr; // Column 3 source pill (anchor for the audio input dropdown)
  Glyph* homeSourceChevronGlyph = nullptr; // dots-vertical on source pill
  Slider* homeBrightnessSlider = nullptr;
  Label* homeBrightnessPct = nullptr;
  Glyph* homeBrightnessGlyph = nullptr;
  Label* bluetoothHeader = nullptr;
  Label* bluetoothEmpty = nullptr;
  Node* bluetoothList = nullptr;
  Glyph* bluetoothRefreshGlyph = nullptr;
  Glyph* bluetoothSettingsGlyph = nullptr;
  std::size_t bluetoothLastCount = 0;
  int homeBtScrollIndex = 0;
  std::vector<Node*> homeBtDeviceRows;

  // Tab 1 — Music
  Image* musicAlbumArt = nullptr;
  Label* musicTitle = nullptr;
  Label* musicArtist = nullptr;
  Label* musicAlbum = nullptr;
  Slider* musicSeek = nullptr;
  Label* musicElapsed = nullptr;
  Label* musicRemaining = nullptr;
  Glyph* musicShuffle = nullptr;
  Glyph* musicPrev = nullptr;
  Glyph* musicPlayPause = nullptr;
  Glyph* musicNext = nullptr;
  Glyph* musicRepeat = nullptr;
  Slider* musicVolume = nullptr;
  Glyph* musicVolumeMuteGlyph = nullptr; // Music tab volume mute toggle glyph
  Label* musicVolumePct = nullptr; // Music tab volume percentage readout
  bool musicIdle = false; // current idle state for Music tab
  // Music tab idle state ("Nothing Playing / Idle")
  Node* musicIdleGroup = nullptr; // idle group node in left area
  Glyph* musicIdleGlyph = nullptr; // 48px disc glyph
  Label* musicIdleTitle = nullptr; // "Nothing Playing"
  Label* musicIdleSubtitle = nullptr; // "Idle"
  // Transport button containers for show/hide when idle
  Flex* musicTransportShuffle = nullptr;
  Flex* musicTransportPrev = nullptr;
  Flex* musicTransportPlayPause = nullptr;
  Flex* musicTransportNext = nullptr;
  Flex* musicTransportRepeat = nullptr;
  Node* musicLyricsCard = nullptr;
  Label* musicLyrics = nullptr;
  std::chrono::steady_clock::time_point lastMprisPositionRefresh = {}; // throttle MPRIS position refresh
  std::int64_t lastMusicTrackLengthUs = 0; // cached track length (browsers may report 0 until metadata loads)
  std::chrono::steady_clock::time_point lastMusicMetadataRefresh = {}; // throttle MPRIS metadata refresh

  // Tab 2 — Clipboard
  Input* clipboardSearch = nullptr;
  Label* clipboardPlaceholder = nullptr;
  std::vector<Node*> clipboardCards;
  std::string clipboardSearchFilter;
  std::string clipboardLastFilter; // last applied search filter
  std::uint64_t clipboardLastSerial = 0; // m_clipboard->changeSerial() last rendered
  int clipboardScrollIndex = 0; // scroll offset into filtered entries (0 = newest)
  std::string clipboardSnapshotHash; // rebuild signature

  // Tab 3 — Alerts
  Label* alertsUnread = nullptr;
  Node* alertsList = nullptr;
  ScrollViewState* alertsScroll = nullptr;
  std::vector<Node*> alertsCards;
  int notificationsScrollIndex = 0; // scroll offset into notifications list (0 = newest)
  std::uint64_t notificationsLastSerial = 0; // m_notifications->changeSerial() last rendered
  std::string notificationsSnapshotHash; // rebuild signature

  // Tab 4 — Shelf
  Node* shelfGrid = nullptr;
  Node* shelfEmptyLabel = nullptr;
  Box* shelfPillButtons[6] = {};
  std::vector<Node*> shelfCards;
  int shelfScrollIndex = 0; // horizontal scroll offset into staged files (0 = leftmost)
  int shelfLastScrollIndex = -1; // last scroll index rendered by updateNotchShelf()
  std::uint64_t shelfLastSerial = 0; // shelf dir scan serial last rendered
  std::string shelfSnapshotHash; // rebuild signature

  // Shelf multi-select state (basenames of staged files selected for Zip/Unzip/Convert).
  std::set<std::string> shelfSelectedFiles;
  std::uint64_t shelfSelectionSerial = 0;   // bumped whenever the selection set changes
  std::uint64_t shelfLastSelectionSerial = 0; // last selection serial rendered by updateNotchShelf()
  Box* shelfHoverPills[6] = {}; // animated #222225 hover fill behind each action pill
  // Double-click detection: single-click toggles selection, double-click opens the file.
  Timer shelfDoubleClickTimer;
  std::optional<std::chrono::steady_clock::time_point> shelfPendingClickTime;
  std::string shelfPendingClickFile;

  // Tab 5 — Notes
  Input* notesQuickInput = nullptr;         // top quick-note input bar
  Node* notesInputPill = nullptr;           // pill container for the input bar
  Flex* notesListContainer = nullptr;       // flex container for the notes list
  VirtualGridView* notesGrid = nullptr;     // VirtualGridView for smooth scrolling
  VirtualGridAdapter* notesAdapter = nullptr; // adapter for VirtualGridView
  Label* notesEmptyLabel = nullptr;         // "No notes yet..." empty-state label
  std::vector<std::pair<std::string, std::string>> notesEntries; // (text, timestamp) pairs
  std::vector<bool> notesPinned;            // parallel pinned flag per entry
  std::set<std::size_t> notesExpanded;        // expanded note entry indices
  float notesScrollY = 0.0F;                // smooth pixel scroll offset for notes list
  std::string notesSnapshotHash;            // rebuild signature

  // Tab 6 — Calendar
  int calYear = 0;
  int calMonth = 0;
  int calSelectedDay = -1;
  Node* calGrid = nullptr;
  Node* calAgendaList = nullptr;
  Label* calSelectedDateLabel = nullptr;
  Label* calMonthLabel = nullptr;
  Flex* calPrevBtn = nullptr;
  Flex* calNextBtn = nullptr;
  Input* calReminderInput = nullptr;
  Node* calReminderInputPill = nullptr;
  ScrollView* calReminderList = nullptr;
  std::vector<Flex*> calReminderRows;
  std::vector<Label*> calReminderTextLabels;
  std::set<std::size_t> calReminderExpanded;
  std::vector<Node*> calDayCells;
  std::string calRemindersSnapshotHash;

  // Tab 7 — Search / App Launcher
  Input* searchInput = nullptr;
  ScrollView* searchResultsList = nullptr;
  std::vector<Node*> searchAppCards;
  std::vector<Node*> searchResultNodes;  // All dynamically created result nodes (cards, icons, labels, areas)
  Label* searchEmptyLabel = nullptr;
  bool searchEmptyShown = false;
  float searchScrollY = 0.0F;
  struct SearchApp { std::string name; std::string exec; std::string path; };
  std::vector<SearchApp> searchAllApps;

  // Tab 8 — Sound / Per-App Audio
  Flex* soundSinkPill = nullptr;          // output sink selector pill (box+label+chevron)
  Label* soundSinkName = nullptr;         // active sink name inside the pill
  Glyph* soundSinkChevronGlyph = nullptr; // chevron-down inside the pill
  Flex* soundMasterMuteBtn = nullptr;     // 32x32 hover button (volume / volume-off)
  Glyph* soundMasterMuteGlyph = nullptr;
  Slider* soundMasterVolume = nullptr;
  Label* soundMasterPct = nullptr;
  Flex* soundSourcePill = nullptr;        // input source selector pill (box+label+chevron)
  Flex* soundMicMuteBtn = nullptr;        // 32x32 hover button (microphone / microphone-off)
  Glyph* soundMicMuteGlyph = nullptr;
  Flex* soundSettingsBtn = nullptr;       // 32x32 settings gear → Control Center audio panel
  Node* soundStreamList = nullptr;        // container for per-app stream rows
  Node* soundAppsViewport = nullptr;      // clipped viewport for per-app stream rows
  std::vector<Node*> soundStreamRows;
  std::vector<Slider*> soundStreamSliders; // tracked per-app sliders (drag capture guard)
  std::string soundStreamSnapshotHash;
  int soundStreamScrollIndex = 0;         // wheel-scroll offset for >3 streams
  float soundAppsScrollY = 0.0F;          // persistent smooth scroll offset for app list
  Label* soundEmptyLabel = nullptr;       // "No active audio applications" label

  // Collapsed-by-default app groups for Tab 8 sound streams.
  struct SoundGroupView {
    std::vector<Slider*> instanceSliders; // per-stream volume sliders (visible when expanded)
    std::vector<Node*> instanceRows;      // per-stream row nodes
    Node* headerCard = nullptr;           // group header card node (for scroll positioning)
    Node* containerCard = nullptr;        // container background card (only for grouped)
    Slider* masterSlider = nullptr;       // master volume slider for the group
    Button* masterMuteBtn = nullptr;      // master mute toggle for the group
    Glyph* chevronGlyph = nullptr;        // chevron glyph (flips on collapse/expand)
    std::string busName;                  // rep node name (group identity key)
    bool collapsed = true;                // collapsed by default
    bool isSingle = false;                // single-instance app: no grouping wrapper
  };
  std::vector<SoundGroupView> soundGroups;

  // Tab 9 — Bluetooth Devices (2-card layout: Connected left + Unified Devices right)
  Node* btConnectedCard = nullptr;     // Left card: power controls + connected device telemetry
  Box* btPowerTrack = nullptr;         // Custom power toggle track box
  Box* btPowerThumb = nullptr;         // Custom power toggle thumb box
  InputArea* btPowerToggleArea = nullptr; // Power toggle click hit-box
  Flex* btSettingsBtn = nullptr;       // Settings gear button (left card header)
  Label* btScanningStatus = nullptr;   // "Scanning..." status indicator (right card header)
  Input* btSearchInput = nullptr;      // Live search text input (right card header)
  std::string btSearchText;            // Current search filter text
  Node* btConnectedViewport = nullptr; // Clipped viewport for connected device rows
  Node* btConnectedList = nullptr;     // Connected device rows container (inside viewport)
  std::vector<Node*> btConnectedRows;
  float btConnectedScrollY = 0.0F;     // Connected list scroll offset
  Node* btDevicesCard = nullptr;       // Right card: unified paired+available device list
  Flex* btScanBtn = nullptr;           // Scan pill button (right card header)
  InputArea* btScanArea = nullptr;     // Scan pill click hit-box
  Node* btDevicesViewport = nullptr;   // Clipped viewport for unified device rows
  Node* btDevicesList = nullptr;       // Unified device rows container (inside viewport)
  Box* btDeviceSlots[3] = {nullptr, nullptr, nullptr};  // 3 fixed row slots (y = 0, 46, 92)
  std::vector<Node*> btDeviceSlotContents[3];           // Content nodes per slot (for cleanup)
  float btDevicesScrollY = 0.0F;       // Unified list scroll offset
  bool needsBluetoothRefresh = false;  // Set by Bluetooth state/devices callbacks to force a refresh
  bool m_bluetoothScanRequested = false;  // Tab/scan-button wants discovery running
  bool m_bluetoothPowerOnPending = false; // Power-on already requested; wait for adapter to power up
  std::size_t m_bluetoothLastActiveTab = 0; // Tracks tab transitions to auto-start discovery on open
  Label* btNoMatchesLabel = nullptr;    // "No matching devices" empty-state for the search filter

  // Tab 10 — System Performance
  Label* sysCpuPct = nullptr;
  Label* sysCpuTemp = nullptr;
  Label* sysCpuLoad = nullptr;
  ProgressBar* sysCpuBar = nullptr;
  Label* sysMemUsed = nullptr;
  Label* sysMemTotal = nullptr;
  Label* sysMemPct = nullptr;
  ProgressBar* sysMemBar = nullptr;
  Label* sysGpuPct = nullptr;
  Label* sysGpuTemp = nullptr;
  ProgressBar* sysGpuBar = nullptr;
  Label* sysDiskUsed = nullptr;
  Label* sysDiskTotal = nullptr;
  Label* sysDiskPct = nullptr;
  ProgressBar* sysDiskBar = nullptr;
  Label* sysNetRx = nullptr;
  Label* sysNetTx = nullptr;

  // Tab 11 — Snippets
  Node* snippetsSidebar = nullptr;
  std::vector<Node*> snippetsRows;
  std::string snippetsSelectedId;
  Input* snippetsNameInput = nullptr;
  Input* snippetsTextInput = nullptr;
  Flex* snippetsSaveBtn = nullptr;
  Flex* snippetsNewBtn = nullptr;
  Flex* snippetsPasteBtn = nullptr;
  Flex* snippetsDeleteBtn = nullptr;

  // Tab 12 — Tools
  Node* toolCards[4] = {};
  Flex* toolPinToggle = nullptr;
  Flex* toolAutoSaveToggle = nullptr;
  Label* toolPinLabel = nullptr;
  Label* toolAutoSaveLabel = nullptr;
};

struct BarInstance {
  std::uint32_t outputName = 0;
  wl_output* output = nullptr;
  std::int32_t scale = 1;
  std::int32_t outputLogicalX = 0;
  std::int32_t outputLogicalY = 0;
  std::int32_t outputLogicalWidth = 0;
  std::int32_t outputLogicalHeight = 0;
  std::size_t barIndex = 0;
  BarConfig barConfig;
  std::unique_ptr<LayerSurface> surface;
  IconResolver iconResolver;
  // sceneRoot must be destroyed before `animations` — ~Node() calls cancelForOwner().
  AnimationManager animations;
  std::unique_ptr<Node> sceneRoot;
  Node* slideRoot = nullptr;
  float slideHiddenDx = 0.0F;
  float slideHiddenDy = 0.0F;
  InputDispatcher inputDispatcher;
  // Gestures for the parts of the bar no widget covers. The sink is never mounted in the scene; it
  // is used only for its scroll-detent accumulator, so dead-zone scrolling quantizes like a widget.
  noctalia::bar::WidgetActionBindings deadZoneBindings;
  InputArea deadZoneAxisSink;
  // Notch scene nodes (only when isNotchMode). notchBackground is the synchronized
  // BarConcaveShape silhouette; the two roots hold collapsed/expanded placeholder content.
  Node* notchCollapsedRoot = nullptr;
  Node* notchExpandedRoot = nullptr;
  Box* notchBackground = nullptr;
  InputArea* notchPillInput = nullptr;
  float hideOpacity = 1.0F;
  // bar-hide/toggle IPC on non-autohide bars: release compositor exclusive zone until bar-show (v4 isVisible=false).
  bool ipcLayoutReleased = false;
  // bar-auto-hide-set off keeps autoHide true until the reveal completes; block hover helpers from replacing it.
  bool autoHideDisablePending = false;
  Timer autoHideDelayTimer;
  // smart_auto_hide: active workspace empty (or overview open) — keep the bar visible.
  bool smartAutoHidePinnedVisible = false;
  bool pointerInside = false;
  float lastPointerSx = 0.0F;
  float lastPointerSy = 0.0F;
  // Dynamic notch mode (dynamic_notch): springs the surface between a collapsed
  // pill (210x34) and an expanded panel (1600x460) instead of widget sections.
  bool isNotchMode = false;
  float notchProgress = 0.0F;    // 0 = collapsed, 1 = expanded
  float notchCurrentWidth = 210.0F;
  float notchCurrentHeight = 34.0F;
  AnimationManager::Id notchAnimationId = 0;
  // Delayed collapse armed when the pointer leaves the expanded surface.
  Timer notchCollapseTimer;
  // Set when expansion starts; Leave events within this window are ignored.
  std::optional<std::chrono::steady_clock::time_point> notchExpandStartedAt;
  // Currently active tab (0..5).
  std::size_t notchActiveTab = 0;
  // When true the notch stays open even when the mouse leaves the surface.
  bool notchPinned = false;
  // Cached scene-graph handles for the 6-tab dashboard.
  NotchDashboard notchDashboard;
  std::size_t attachedPopupCount = 0;
  // Hover progress (0..1) for notch hover pill boxes, keyed by pill Box*.
  std::unordered_map<Box*, float> m_notchPillHover;
  // Last region sent for dead_zone.click_through; skips resending an unchanged region every layout pass.
  std::optional<std::vector<InputRect>> clickThroughInputRegion;

  // Bar background, shadow, and layout sections (start/center/end along main axis)
  Box* bg = nullptr;
  Box* shadow = nullptr;
  Node* shadowLeftClip = nullptr;
  Node* shadowRightClip = nullptr;
  Box* shadowLeft = nullptr;
  Box* shadowRight = nullptr;
  Node* contentClip = nullptr;
  // Unclipped layer between the bar background and contentClip; hosts the hover pills of
  // capsule-less widgets so they neither affect layout nor get clipped at section boundaries.
  Node* hoverUnderlay = nullptr;
  Node* startSlot = nullptr;
  Node* centerSlot = nullptr;
  Node* endSlot = nullptr;
  Flex* startSection = nullptr;
  Flex* centerSection = nullptr;
  Flex* endSection = nullptr;

  std::vector<std::unique_ptr<Widget>> startWidgets;
  std::vector<std::unique_ptr<Widget>> centerWidgets;
  std::vector<std::unique_ptr<Widget>> endWidgets;
  std::vector<BarCapsuleRun> startCapsuleRuns;
  std::vector<BarCapsuleRun> centerCapsuleRuns;
  std::vector<BarCapsuleRun> endCapsuleRuns;

  // Maps each widget's root node to its Widget so hover-change events resolve to the owning widget.
  std::unordered_map<const Node*, Widget*> widgetByRoot;
  Widget* hoverHighlightWidget = nullptr;
  // Peek-enabled widget that is revealed or waiting out its peek_delay_ms; null when none.
  Widget* peekWidget = nullptr;
  Timer widgetPeekDelayTimer;

  Signal<>::ScopedConnection paletteConn;
  std::optional<AttachedPanelGeometry> attachedPanelGeometry;
};
