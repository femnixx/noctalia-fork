#include "shell/bar/widgets/media_widget.h"

#include "core/deferred_call.h"
#include "core/log.h"
#include "dbus/mpris/mpris_art.h"
#include "dbus/mpris/mpris_service.h"
#include "i18n/i18n.h"
#include "net/http_client.h"
#include "render/core/renderer.h"
#include "render/scene/input_area.h"
#include "shell/bar/bar.h"
#include "ui/builders.h"
#include "ui/controls/image.h"
#include "ui/palette.h"
#include "ui/style.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <numbers>
#include <wayland-client-protocol.h>

using namespace mpris;

namespace {

  const Logger kLog{"media"};

  constexpr float kMediaUnit = 36.0F;

  std::string playPauseGlyph(const std::string& playbackStatus) {
    return playbackStatus == "Playing" ? "media-pause" : "media-play";
  }

  const MprisPlayerInfo* pickRepresentative(const std::vector<MprisPlayerInfo>& players) {
    const MprisPlayerInfo* paused = nullptr;
    const MprisPlayerInfo* first = &players.front();
    for (const auto& p : players) {
      if (p.playbackStatus == "Playing") {
        return &p;
      }
      if (paused == nullptr && p.playbackStatus == "Paused") {
        paused = &p;
      }
    }
    return paused != nullptr ? paused : first;
  }

  std::size_t groupsCountByIdentity(const std::vector<MprisPlayerInfo>& players) {
    std::vector<std::string> identities;
    identities.reserve(players.size());
    for (const auto& p : players) {
      identities.push_back(p.identity.empty() ? p.busName : p.identity);
    }
    std::ranges::sort(identities);
    identities.erase(std::ranges::unique(identities).begin(), identities.end());
    return identities.size();
  }

} // namespace

MediaWidget::MediaWidget(MprisService* mpris, HttpClient* httpClient, wl_output* /*output*/, Options options)
    : m_mpris(mpris), m_httpClient(httpClient), m_maxWidth(static_cast<float>(options.maxWidth)),
      m_minWidth(static_cast<float>(options.minWidth)), m_artSize(static_cast<float>(options.artSize)),
      m_titleScrollMode(options.titleScrollMode), m_hideWhenNoMedia(options.hideWhenNoMedia),
      m_hideWhenIdle(options.hideWhenIdle), m_rotateAlbumArt(options.rotateAlbumArt),
      m_albumArtOnly(options.albumArtOnly), m_hideAlbumArt(options.hideAlbumArt), m_hideArtist(options.hideArtist),
      m_artistFirst(options.artistFirst), m_showProgress(options.showProgress), m_glyphPosition(options.glyphPosition) {
  setPeek(options.peek && !options.albumArtOnly && !options.hideAlbumArt, options.peekDelayMs);
}

void MediaWidget::buildGroups(Renderer& renderer) {
  const float scale = contentScale();

  // Clear existing group views.
  for (auto& g : m_groups) {
    g.card = nullptr;
    g.header = nullptr;
    g.collapseBtn = nullptr;
    g.appName = nullptr;
    g.masterVolume = nullptr;
    g.masterPlayPause = nullptr;
    g.instancesContainer = nullptr;
    g.instanceRows.clear();
    g.instanceVolumes.clear();
    g.instanceBusNames.clear();
  }
  m_groups.clear();

  if (m_groupsContainer != nullptr) {
    while (!m_groupsContainer->children().empty()) {
      m_groupsContainer->removeChild(m_groupsContainer->children().front().get());
    }
  }

  if (m_mpris == nullptr) {
    return;
  }

  const auto players = m_mpris->listPlayers();
  if (players.empty()) {
    return;
  }

  // Group players by identity.
  struct Group {
    std::string identity;
    std::vector<MprisPlayerInfo> players;
    bool collapsed = true;
  };
  std::vector<Group> groups;
  for (const auto& p : players) {
    bool found = false;
    for (auto& g : groups) {
      if (g.identity == p.identity) {
        g.players.push_back(p);
        found = true;
        break;
      }
    }
    if (!found) {
      groups.push_back({p.identity, {p}});
    }
  }

  std::ranges::sort(groups, {}, &Group::identity);

  const float cardWidth = m_maxWidth * m_contentScale;
  const float masterVolWidth = 60.0F * scale;

  for (auto& g : groups) {
    const auto* rep = pickRepresentative(g.players);
    const std::string identity = g.identity.empty() ? rep->busName : g.identity;

    // Card column.
    auto card = ui::column(ui::FlexProps{
        .align = FlexAlign::Stretch,
        .gap = Style::spaceXs * scale,
        .fill = colorSpecFromRole(ColorRole::Surface),
        .radius = Style::scaledRadiusLg(scale),
    });

    // ---- Header row (clickable to toggle collapse) ----
    auto header = ui::row(ui::FlexProps{
        .align = FlexAlign::Center,
        .gap = Style::spaceXs * scale,
    });

    // Chevron button.
    auto collapseBtn = ui::button({
        .glyph = g.collapsed ? "chevron-right" : "chevron-down",
        .glyphSize = Style::fontSizeBody * scale * 0.75F,
        .variant = ButtonVariant::Ghost,
        .minWidth = Style::controlHeightSm * scale,
        .minHeight = Style::controlHeightSm * scale,
        .padding = Style::spaceXs * scale,
        .radius = Style::scaledRadiusLg(scale),
    });
    collapseBtn->setOnClick([this, idx = m_groups.size()]() {
      toggleGroup(idx);
    });
    header->addChild(std::move(collapseBtn));

    // App name label.
    auto appNameLbl = ui::label({
        .text = identity,
        .fontSize = Style::fontSizeBody * scale,
        .fontWeight = FontWeight::Bold,
        .color = colorSpecFromRole(ColorRole::Primary),
        .flexGrow = 1.0F,
    });
    appNameLbl->setMaxWidth(cardWidth - masterVolWidth - Style::spaceSm * scale * 4.0F - Style::controlHeightSm * scale);
    header->addChild(std::move(appNameLbl));

    // Master volume slider.
    auto masterVol = ui::slider({
        .minValue = 0.0,
        .maxValue = 1.0,
        .step = 0.01,
        .trackHeight = 4.0F * scale,
        .thumbSize = 10.0F * scale,
        .controlHeight = (Style::controlHeight + Style::spaceXs) * scale,
        .wheelAdjustEnabled = false,
        .width = masterVolWidth,
    });
    masterVol->setValue(rep->volume);
    const std::string masterBusName = rep->busName;
    masterVol->setOnValueChanged([this, idx = m_groups.size()](double value) {
      setGroupVolume(idx, value);
    });
    header->addChild(std::move(masterVol));

    // Master play/pause button.
    auto masterPlayPause = ui::button({
        .glyph = playPauseGlyph(rep->playbackStatus),
        .variant = ButtonVariant::Primary,
        .minWidth = Style::controlHeightSm * scale,
        .minHeight = Style::controlHeightSm * scale,
        .padding = Style::spaceSm * scale,
        .radius = Style::scaledRadiusLg(scale),
    });
    masterPlayPause->setOnClick([this, idx = m_groups.size()]() {
      if (idx < m_groups.size() && m_mpris != nullptr) {
        const auto& g = m_groups[idx];
        for (const auto& busName : g.instanceBusNames) {
          m_mpris->playPause(busName);
        }
        this->requestUpdate();
      }
    });
    header->addChild(std::move(masterPlayPause));

    card->addChild(std::move(header));

    // ---- Instances container (visible when expanded) ----
    auto instancesContainer = ui::column(ui::FlexProps{
        .align = FlexAlign::Stretch,
        .gap = Style::spaceXs * scale,
        .visible = !g.collapsed,
    });

    std::vector<std::string> instanceBusNames;
    for (std::size_t i = 0; i < g.players.size(); ++i) {
      const auto& player = g.players[i];

      auto instanceRow = ui::row(ui::FlexProps{
          .align = FlexAlign::Center,
          .gap = Style::spaceXs * scale,
      });

      // Instance title.
      auto titleLbl = ui::label({
          .text = player.title.empty() ? player.identity : player.title,
          .fontSize = Style::fontSizeCaption * scale,
          .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
          .maxLines = 1,
          .ellipsize = TextEllipsize::End,
          .flexGrow = 1.0F,
      });
      titleLbl->setMaxWidth(cardWidth - 60.0F * scale - Style::spaceSm * scale * 4.0F);
      instanceRow->addChild(std::move(titleLbl));

      // Instance volume slider.
      auto instanceVol = ui::slider({
          .minValue = 0.0,
          .maxValue = 1.0,
          .step = 0.01,
          .trackHeight = 4.0F * scale,
          .thumbSize = 10.0F * scale,
          .controlHeight = (Style::controlHeight + Style::spaceXs) * scale,
          .wheelAdjustEnabled = false,
          .width = kMediaUnit * 3.5F * scale,
      });
      instanceVol->setValue(player.volume);
      const std::string instBusName = player.busName;
      instanceVol->setOnValueChanged([this, gIdx = m_groups.size(), iIdx = i](double value) {
        setInstanceVolume(gIdx, iIdx, value);
      });
      instanceRow->addChild(std::move(instanceVol));

      instancesContainer->addChild(std::move(instanceRow));
      instanceBusNames.push_back(player.busName);
    }

    card->addChild(std::move(instancesContainer));

    GroupView gv;
    gv.card = static_cast<Flex*>(card.get());
    gv.collapseBtn = nullptr;
    gv.appName = nullptr;
    gv.masterVolume = nullptr;
    gv.masterPlayPause = nullptr;
    gv.instancesContainer = static_cast<Flex*>(instancesContainer.get());
    gv.collapsed = g.collapsed;
    gv.busName = rep->busName;
    gv.instanceBusNames = instanceBusNames;

    // Resolve direct pointers from header children: [collapseBtn, appNameLbl, masterVol, masterPlayPause]
    auto& headerChildren = header->children();
    if (headerChildren.size() > 0) {
      gv.collapseBtn = static_cast<Button*>(headerChildren.at(0).get());
    }
    if (headerChildren.size() > 1) {
      gv.appName = static_cast<Label*>(headerChildren.at(1).get());
    }
    if (headerChildren.size() > 2) {
      gv.masterVolume = static_cast<Slider*>(headerChildren.at(2).get());
    }
    if (headerChildren.size() > 3) {
      gv.masterPlayPause = static_cast<Button*>(headerChildren.at(3).get());
    }

    // Resolve instance row containers and volume sliders.
    if (gv.instancesContainer != nullptr) {
      auto& instanceChildren = gv.instancesContainer->children();
      for (std::size_t i = 0; i < instanceChildren.size(); ++i) {
        auto* rowNode = static_cast<Flex*>(instanceChildren.at(i).get());
        gv.instanceRows.push_back(rowNode);
        auto& rowChildren = rowNode->children();
        if (rowChildren.size() > 1) {
          gv.instanceVolumes.push_back(static_cast<Slider*>(rowChildren.at(1).get()));
        }
      }
    }

    m_groups.push_back(std::move(gv));
    m_groupsContainer->addChild(std::move(card));
  }

  m_groupsContainer->layout(renderer);
}

void MediaWidget::toggleGroup(std::size_t groupIdx) {
  if (groupIdx >= m_groups.size()) {
    return;
  }
  auto& g = m_groups[groupIdx];
  g.collapsed = !g.collapsed;
  if (g.collapseBtn != nullptr) {
    g.collapseBtn->setGlyph(g.collapsed ? "chevron-right" : "chevron-down");
  }
  if (g.instancesContainer != nullptr) {
    g.instancesContainer->setVisible(!g.collapsed);
  }
  this->requestUpdate();
}

void MediaWidget::setGroupVolume(std::size_t groupIdx, double volume) {
  if (groupIdx >= m_groups.size() || m_mpris == nullptr) {
    return;
  }
  auto& g = m_groups[groupIdx];
  for (const auto& busName : g.instanceBusNames) {
    m_mpris->setVolume(busName, volume);
  }
  this->requestUpdate();
}

void MediaWidget::setInstanceVolume(std::size_t groupIdx, std::size_t instanceIdx, double volume) {
  if (groupIdx >= m_groups.size() || m_mpris == nullptr) {
    return;
  }
  auto& g = m_groups[groupIdx];
  if (instanceIdx >= g.instanceBusNames.size()) {
    return;
  }
  m_mpris->setVolume(g.instanceBusNames[instanceIdx], volume);
  this->requestUpdate();
}

void MediaWidget::refreshGroup(Renderer& renderer, std::size_t groupIdx, const MprisPlayerInfo& rep) {
  if (groupIdx >= m_groups.size()) {
    return;
  }
  auto& g = m_groups[groupIdx];

  // App name.
  if (g.appName != nullptr) {
    const std::string text = rep.identity.empty() ? rep.busName : rep.identity;
    if (g.appName->text() != text) {
      g.appName->setText(text);
    }
  }

  // Master play/pause glyph.
  if (g.masterPlayPause != nullptr) {
    bool anyPlaying = false;
    bool anyPausable = false;
    for (const auto& busName : g.instanceBusNames) {
      if (auto it = m_mpris->players().find(busName); it != m_mpris->players().end()) {
        if (it->second.playbackStatus == "Playing") {
          anyPlaying = true;
        }
        if (it->second.canPlay || it->second.canPause) {
          anyPausable = true;
        }
      }
    }
    g.masterPlayPause->setGlyph(anyPlaying ? "media-pause" : "media-play");
    g.masterPlayPause->setEnabled(anyPausable);
  }

  // Master volume slider.
  if (g.masterVolume != nullptr && !g.masterVolume->dragging()) {
    g.masterVolume->setValue(rep.volume);
  }

  // Update each instance row.
  for (std::size_t i = 0; i < g.instanceBusNames.size(); ++i) {
    const auto& busName = g.instanceBusNames[i];
    const MprisPlayerInfo* player = nullptr;
    if (auto it = m_mpris->players().find(busName); it != m_mpris->players().end()) {
      player = &it->second;
    }
    if (player == nullptr) {
      continue;
    }

    // Instance volume slider.
    if (i < g.instanceVolumes.size() && g.instanceVolumes[i] != nullptr && !g.instanceVolumes[i]->dragging()) {
      g.instanceVolumes[i]->setValue(player->volume);
    }
  }
}

void MediaWidget::create() {
  const float scale = contentScale();

  auto area = ui::inputArea({});
  area->setOnEnter([this](const InputArea::PointerData&) {
    this->requestUpdate();
  });
  area->setOnLeave([this] {
    this->requestUpdate();
  });
  m_area = area.get();

  // Groups container — one collapsible card per app-identity group.
  auto groupsContainer = ui::column({
      .out = &m_groupsContainer,
      .align = FlexAlign::Stretch,
      .gap = Style::spaceXs * scale,
  });
  area->addChild(std::move(groupsContainer));

  setRoot(std::move(area));
}

void MediaWidget::doLayout(Renderer& renderer, float containerWidth, float containerHeight) {
  auto* rootNode = root();
  if (rootNode == nullptr || m_groupsContainer == nullptr) {
    return;
  }

  const bool wasVertical = m_isVertical;
  m_isVertical = containerHeight > containerWidth;

  rootNode->setSize(containerWidth, containerHeight);
  rootNode->layout(renderer);

  const float contentWidth = std::max(0.0F, containerWidth);
  m_groupsContainer->setSize(contentWidth, 0.0F);
  m_groupsContainer->layout(renderer);

  // Layout each group card.
  for (auto& g : m_groups) {
    if (g.card != nullptr) {
      g.card->setSize(contentWidth, 0.0F);
      g.card->layout(renderer);
    }
  }
}

void MediaWidget::doUpdate(Renderer& renderer) {
  std::vector<MprisPlayerInfo> players;
  if (m_mpris != nullptr) {
    players = m_mpris->listPlayers();
  }

  // Show/hide based on presence of players.
  const bool noPlayers = players.empty();
  syncWidgetVisibility(!noPlayers);

  // Rebuild groups if structure changed.
  bool needsRebuild = m_groups.size() != groupsCountByIdentity(players);
  if (!needsRebuild && m_mpris != nullptr) {
    std::vector<std::string> currentIdentities;
    currentIdentities.reserve(players.size());
    for (const auto& p : players) {
      currentIdentities.push_back(p.identity.empty() ? p.busName : p.identity);
    }
    std::ranges::sort(currentIdentities);
    std::vector<std::string> groupIdentities;
    groupIdentities.reserve(m_groups.size());
    for (const auto& g : m_groups) {
      if (auto it = m_mpris->players().find(g.busName); it != m_mpris->players().end()) {
        groupIdentities.push_back(it->second.identity.empty() ? it->second.busName : it->second.identity);
      }
    }
    std::ranges::sort(groupIdentities);
    needsRebuild = currentIdentities != groupIdentities;
  }

  if (needsRebuild) {
    buildGroups(renderer);
  }

  // Update each group with its representative player.
  std::size_t playerIdx = 0;
  for (auto& g : m_groups) {
    const MprisPlayerInfo* rep = nullptr;
    for (std::size_t i = playerIdx; i < players.size(); ++i) {
      if (g.busName == players[i].busName) {
        rep = &players[i];
        playerIdx = i + 1;
        break;
      }
    }
    if (rep == nullptr && !m_groups.empty()) {
      rep = &players[playerIdx];
      playerIdx++;
    }
    if (rep != nullptr) {
      refreshGroup(renderer, static_cast<std::size_t>(&g - m_groups.data()), *rep);
    }
  }
}

bool MediaWidget::needsFrameTick() const {
  return m_rotateAlbumArt && m_art != nullptr && m_art->hasImage();
}

void MediaWidget::onFrameTick(float deltaMs) {
  constexpr float kRotationsPerSecond = 0.1F;
  constexpr float kTwoPi = 2.0F * std::numbers::pi_v<float>;
  constexpr float kMaxStepMs = 50.0F;

  m_artRotation += (kTwoPi * kRotationsPerSecond) * (std::min(deltaMs, kMaxStepMs) / 1000.0F);
  if (m_artRotation >= kTwoPi) {
    m_artRotation -= kTwoPi;
  }
  if (m_art != nullptr) {
    m_art->setRotation(m_artRotation);
    requestRedraw();
  }
}

void MediaWidget::applyTitleScrollMode(bool titleVisible) {
  // No scrolling label in group mode.
}

void MediaWidget::syncWidgetVisibility(bool showWidget) {
  if (Node* rootNode = root();
      rootNode != nullptr && (rootNode->visible() != showWidget || rootNode->participatesInLayout() != showWidget)) {
    rootNode->setVisible(showWidget);
    rootNode->setParticipatesInLayout(showWidget);
    requestUpdate();
  }
}

void MediaWidget::syncProgress(const std::optional<MprisPlayerInfo>& active) {
  // Progress bar not used in group mode.
}

bool MediaWidget::progressFillEligible(const std::optional<MprisPlayerInfo>& active) const noexcept {
  return false;
}

std::optional<MprisPlayerInfo> MediaWidget::activePlayer() const {
  return m_mpris != nullptr ? m_mpris->activePlayer() : std::nullopt;
}

std::string MediaWidget::buildDisplayText(const MprisPlayerInfo& player, bool hideArtist, bool artistFirst) {
  std::string artists = hideArtist ? std::string() : joinArtists(player.artists);
  if (!player.title.empty() && !artists.empty()) {
    if (artistFirst) {
      return artists + " - " + player.title;
    }
    return player.title + " - " + artists;
  }
  if (!player.title.empty()) {
    return player.title;
  }
  if (!artists.empty()) {
    return artists;
  }
  if (!player.identity.empty()) {
    return player.identity;
  }
  if (!player.busName.empty()) {
    return player.busName;
  }
  if (player.playbackStatus == "Playing") {
    return i18n::tr("bar.widgets.media.playing");
  }
  return i18n::tr("bar.widgets.media.nothing-playing");
}
