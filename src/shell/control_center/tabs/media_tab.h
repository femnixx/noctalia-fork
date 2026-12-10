#pragma once

#include "core/timer_manager.h"
#include "dbus/mpris/mpris_service.h"
#include "shell/control_center/tab.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

class Button;
class ContextMenuPopup;
class Flex;
class HttpClient;
class Image;
class Label;
class MprisService;
class PipeWireSpectrum;
class RenderContext;
class Slider;
class AudioVisualizer;
class ConfigService;
class WaylandConnection;

class MediaTab : public Tab {
public:
  MediaTab(
      MprisService* mpris, HttpClient* httpClient, PipeWireSpectrum* spectrum, ConfigService* config,
      WaylandConnection* wayland, RenderContext* renderContext
  );
  ~MediaTab() override;

  std::unique_ptr<Flex> create() override;
  std::unique_ptr<Flex> createHeaderActions() override;
  void onFrameTick(float deltaMs, Renderer& renderer) override;
  void setActive(bool active) override;
  void onClose() override;
  bool dismissTransientUi() override;

private:
  void doLayout(Renderer& renderer, float contentWidth, float bodyHeight) override;
  void doUpdate(Renderer& renderer) override;
  void refresh(Renderer& renderer);
  void clearArt(Renderer& renderer);
  void commitPendingSeek(double valueSeconds);
  void toggleVisualizer();
  void updateSpectrumSubscription();

  void openPlayerMenu();

  // Build (or rebuild) one collapsible card per app-identity group.
  void buildGroups(Renderer& renderer);
  // Toggle a group between collapsed and expanded.
  void toggleGroup(std::size_t groupIdx);
  // Set volume for all instances in a group (master slider).
  void setGroupVolume(std::size_t groupIdx, double volume);
  // Set volume for a single instance.
  void setInstanceVolume(std::size_t groupIdx, std::size_t instanceIdx, double volume);
  // Refresh the content of an existing group card for the given representative player.
  void refreshGroup(Renderer& renderer, std::size_t groupIdx, const MprisPlayerInfo& rep);

  // Guard token for deferred callbacks that run on the next main-loop tick.
  std::shared_ptr<void> m_aliveGuard = std::make_shared<int>(0);

  MprisService* m_mpris = nullptr;
  HttpClient* m_httpClient = nullptr;
  PipeWireSpectrum* m_spectrum = nullptr;
  ConfigService* m_config = nullptr;
  WaylandConnection* m_wayland = nullptr;
  RenderContext* m_renderContext = nullptr;
  std::uint64_t m_spectrumListenerId = 0;
  bool m_active = false;

  Flex* m_rootLayout = nullptr;
  Flex* m_mediaColumn = nullptr;
  Flex* m_groupsContainer = nullptr;
  Flex* m_visualizerColumn = nullptr;
  Flex* m_visualizerBody = nullptr;
  AudioVisualizer* m_visualizerSpectrum = nullptr;
  Button* m_toggleVisualizerButton = nullptr;
  bool m_showVisualizer = true;
  Button* m_playerMenuButton = nullptr;
  std::unique_ptr<ContextMenuPopup> m_playerMenuPopup;
  Flex* m_emptyState = nullptr;
  Label* m_emptyLabel = nullptr;

  // One view per app-identity group.
  struct GroupView {
    Flex* card = nullptr;
    Flex* header = nullptr;             // Clickable header row (toggle collapse)
    Label* appName = nullptr;           // App identity label
    Button* collapseBtn = nullptr;      // ▼ / ► chevron
    Slider* masterVolume = nullptr;     // Master volume slider (always visible)
    Button* masterPlayPause = nullptr;  // Master play/pause toggle (always visible)
    Flex* instancesContainer = nullptr; // Column of instance rows (visible when expanded)
    std::vector<Flex*> instanceRows;    // Per-instance row containers
    std::vector<Slider*> instanceVolumes; // Per-instance volume sliders
    std::vector<std::string> instanceBusNames;
    bool collapsed = true;
    std::string busName; // representative bus name for controls
  };
  std::vector<GroupView> m_groups;

  std::string m_lastArtPath;
  std::string m_lastBusName;
  std::string m_lastPlaybackStatus;
  std::string m_lastLoopStatus;
  bool m_lastShuffle = false;
  bool m_syncingProgress = false;
  std::int64_t m_pendingSeekUs = -1;
  std::string m_pendingSeekBusName;
  std::chrono::steady_clock::time_point m_pendingSeekUntil;
  std::chrono::steady_clock::time_point m_progressSettleUntil;
  bool m_playerMenuOpen = false;
  std::vector<std::string> m_playerBusNames;
  std::unordered_set<std::string> m_pendingArtDownloads;
  std::string m_positionBusName;
  std::string m_positionTrackId;
  std::string m_positionTrackSignature;
  std::int64_t m_positionUs = 0;
  std::int64_t m_lastTrackLengthUs = 0;
  std::chrono::steady_clock::time_point m_positionSampleAt;
  std::optional<MprisPlayerInfo> m_lastActiveSnapshot;
  std::chrono::steady_clock::time_point m_lastActiveSeenAt;
  std::chrono::steady_clock::time_point m_nextRealtimeUpdateAt;
  std::chrono::steady_clock::time_point m_lastRealtimeMprisPollAt;
  Timer m_progressTimer;
};
