#include "shell/control_center/tabs/media_tab.h"

#include "config/config_service.h"
#include "core/deferred_call.h"
#include "core/log.h"
#include "dbus/mpris/mpris_art.h"
#include "dbus/mpris/mpris_service.h"
#include "i18n/i18n.h"
#include "net/http_client.h"
#include "pipewire/pipewire_spectrum.h"
#include "render/core/renderer.h"
#include "render/scene/node.h"
#include "shell/control_center/tab.h"
#include "shell/panel/panel_button_style.h"
#include "shell/panel/panel_manager.h"
#include "shell/visuals/audio_visualizer.h"
#include "ui/builders.h"
#include "ui/controls/context_menu.h"
#include "ui/controls/context_menu_popup.h"
#include "ui/controls/image.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

using namespace control_center;
using namespace mpris;

namespace {

  const Logger kLog{"media_tab"};

  constexpr float kMediaUnit = 36.0F;

  constexpr float kArtworkSize = kMediaUnit * 6;
  constexpr float kMediaControlsHeight = kMediaUnit + Style::spaceXs;
  constexpr float kMediaPlayPauseHeight = kMediaUnit + Style::spaceSm;
  constexpr float kGroupArtworkSize = kMediaUnit * 3;
  constexpr float kInstanceRowHeight = kMediaUnit * 2;
  constexpr auto kNoActivePlayerGrace = std::chrono::milliseconds(2000);
  constexpr auto kTransientPositionRegressionWindow = std::chrono::milliseconds(1500);
  constexpr std::int64_t kTransientPositionRegressionFloorUs = 5'000'000;
  constexpr std::int64_t kTransientPositionRegressionCeilingUs = 1'500'000;
  constexpr std::int64_t kTransientPositionRegressionDeltaUs = 5'000'000;
  constexpr std::int64_t kSeekArrivedToleranceUs = 1'500'000;
  constexpr std::int64_t kSeekNearZeroUs = 2'000'000;
  constexpr auto kProgressSettleHold = std::chrono::milliseconds(2500);
  constexpr auto kPendingSeekTimeout = std::chrono::milliseconds(5000);

  std::string playPauseGlyph(const std::string& playbackStatus) {
    return playbackStatus == "Playing" ? "media-pause" : "media-play";
  }

  int groupArtDecodeSize(float scale) {
    return static_cast<int>(std::round(kGroupArtworkSize * scale));
  }

  constexpr int kVisualizerBandCount = 32;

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

} // namespace

std::size_t groupsCountByIdentity(const std::vector<MprisPlayerInfo>& players);

MediaTab::MediaTab(
    MprisService* mpris, HttpClient* httpClient, PipeWireSpectrum* spectrum, ConfigService* config,
    WaylandConnection* wayland, RenderContext* renderContext
)
    : m_mpris(mpris), m_httpClient(httpClient), m_spectrum(spectrum), m_config(config), m_wayland(wayland),
      m_renderContext(renderContext) {}

MediaTab::~MediaTab() { m_aliveGuard.reset(); }

void MediaTab::openPlayerMenu() {
  if (m_playerMenuPopup == nullptr || m_mpris == nullptr || m_playerMenuButton == nullptr) {
    return;
  }

  const auto pinnedBusName = m_mpris->pinnedPlayerPreference();
  std::vector<ContextMenuControlEntry> entries;
  entries.reserve(m_playerBusNames.size() + 1);
  entries.push_back(
      {.id = 0,
       .label = i18n::tr("control-center.media.active-player"),
       .enabled = true,
       .separator = false,
       .hasSubmenu = false}
  );
  for (std::size_t i = 0; i < m_playerBusNames.size(); ++i) {
    const auto& busName = m_playerBusNames[i];
    const bool selected = pinnedBusName.has_value() && busName == *pinnedBusName;
    std::string identity;
    if (auto it = m_mpris->players().find(busName); it != m_mpris->players().end()) {
      identity = it->second.identity;
    }
    const std::string label = (selected ? "• " : "") + (identity.empty() ? busName : identity);
    entries.push_back(
        {.id = static_cast<std::int32_t>(i + 1),
         .label = label,
         .enabled = true,
         .separator = false,
         .hasSubmenu = false}
  );
  }

  Flex* anchor = m_playerMenuButton->parent() != nullptr ? static_cast<Flex*>(m_playerMenuButton->parent())
                                                          : static_cast<Flex*>(m_groupsContainer);
  if (anchor == nullptr) {
    return;
  }

  const auto parentCtx = PanelManager::instance().fallbackPopupParentContext();
  if (!parentCtx.has_value()) {
    return;
  }

  float anchorAbsX = 0.0F;
  float anchorAbsY = 0.0F;
  Node::absolutePosition(anchor, anchorAbsX, anchorAbsY);

  const float scale = contentScale();
  const float cardWidth = m_groupsContainer != nullptr ? std::max(1.0F, m_groupsContainer->width()) : 240.0F * scale;
  const float minMenuWidth = std::min(cardWidth, std::max(kMediaUnit * 4.2F * scale, kMediaUnit * 6.0F * scale));

  if (m_config != nullptr) {
    m_playerMenuPopup->setShadowConfig(m_config->config().shell.shadow);
  }
  PanelManager::instance().beginAttachedPopup(parentCtx->surface);
  PanelManager::instance().setActivePopup(m_playerMenuPopup.get());

  m_playerMenuPopup->setOnDismissed([parentSurface = parentCtx->surface] {
    PanelManager::instance().clearActivePopup();
    PanelManager::instance().endAttachedPopup(parentSurface);
  });

  m_playerMenuPopup->open(
      ContextMenuPopupRequest{
          .entries = std::move(entries),
          .minMenuWidth = minMenuWidth,
          .maxMenuWidth = Style::menuAutoMaxWidth * scale,
          .maxVisible = 10,
          .anchor =
              PopupAnchorRect{
                  .x = static_cast<std::int32_t>(anchorAbsX),
                  .y = static_cast<std::int32_t>(anchorAbsY),
                  .width = static_cast<std::int32_t>(anchor->width()),
                  .height = static_cast<std::int32_t>(anchor->height()),
              },
          .parent =
              PopupSurfaceParent{
                  .attach = parentCtx->attach,
                  .output = parentCtx->output,
              },
          .pointerParentSurface = parentCtx->surface,
      }
  );

  m_playerMenuOpen = true;
}

void MediaTab::toggleGroup(std::size_t groupIdx) {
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
  PanelManager::instance().requestLayout();
}

void MediaTab::setGroupVolume(std::size_t groupIdx, double volume) {
  if (groupIdx >= m_groups.size() || m_mpris == nullptr) {
    return;
  }
  auto& g = m_groups[groupIdx];
  for (const auto& busName : g.instanceBusNames) {
    m_mpris->setVolume(busName, volume);
  }
  PanelManager::instance().refresh();
}

void MediaTab::setInstanceVolume(std::size_t groupIdx, std::size_t instanceIdx, double volume) {
  if (groupIdx >= m_groups.size() || m_mpris == nullptr) {
    return;
  }
  auto& g = m_groups[groupIdx];
  if (instanceIdx >= g.instanceBusNames.size()) {
    return;
  }
  m_mpris->setVolume(g.instanceBusNames[instanceIdx], volume);
  PanelManager::instance().refresh();
}

void MediaTab::buildGroups(Renderer& renderer) {
  const float scale = contentScale();

  // Clear existing group views.
  for (auto& g : m_groups) {
    g.card = nullptr;
    g.header = nullptr;
    g.appName = nullptr;
    g.collapseBtn = nullptr;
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

  const float cardWidth = kMediaUnit * 11.0F * scale;
  const float masterVolWidth = kMediaUnit * 4.0F * scale;

  for (auto& g : groups) {
    const auto* rep = pickRepresentative(g.players);
    const std::string identity = g.identity.empty() ? rep->busName : g.identity;
    const bool collapsed = true;

    // Card column.
    auto card = ui::column({
        .align = FlexAlign::Stretch,
        .gap = Style::spaceXs * scale,
        .configure = [scale, opacity = panelCardOpacity()](Flex& c) { applySectionCardStyle(c, scale, opacity); },
    });

    // ---- Header row (clickable to toggle collapse) ----
    auto header = ui::row({
        .align = FlexAlign::Center,
        .gap = Style::spaceXs * scale,
    });

    // Chevron button.
    auto collapseBtn = ui::button({
        .glyph = collapsed ? "chevron-right" : "chevron-down",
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
    appNameLbl->setMaxWidth(cardWidth - masterVolWidth - Style::spaceSm * scale * 4.0F);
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
    masterVol->setOnValueChanged([this, idx = m_groups.size(), busName = masterBusName](double value) {
      setGroupVolume(idx, value);
    });
    header->addChild(std::move(masterVol));

    // Master play/pause button.
    auto masterPlayPause = ui::button({
        .glyph = playPauseGlyph(rep->playbackStatus),
        .variant = ButtonVariant::Primary,
        .minWidth = kMediaPlayPauseHeight * scale,
        .minHeight = kMediaPlayPauseHeight * scale,
        .padding = Style::spaceSm * scale,
        .radius = Style::scaledRadiusLg(scale),
    });
    masterPlayPause->setOnClick([this, idx = m_groups.size()]() {
      // Toggle play/pause on all instances in the group.
      if (idx < m_groups.size() && m_mpris != nullptr) {
        const auto& g = m_groups[idx];
        for (const auto& busName : g.instanceBusNames) {
          m_mpris->playPause(busName);
        }
        PanelManager::instance().refresh();
      }
    });
    header->addChild(std::move(masterPlayPause));

    card->addChild(std::move(header));

    // ---- Instances container (visible when expanded) ----
    auto instancesContainer = ui::column({
        .align = FlexAlign::Stretch,
        .gap = Style::spaceXs * scale,
        .visible = !collapsed,
    });

    std::vector<std::string> instanceBusNames;
    for (std::size_t i = 0; i < g.players.size(); ++i) {
      const auto& player = g.players[i];

      auto instanceRow = ui::row({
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
      titleLbl->setMaxWidth(cardWidth - kGroupArtworkSize * scale - masterVolWidth - Style::spaceSm * scale * 4.0F);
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
    gv.appName = nullptr;
    gv.collapseBtn = nullptr;
    gv.masterVolume = nullptr;
    gv.masterPlayPause = nullptr;
    gv.instancesContainer = static_cast<Flex*>(instancesContainer.get());
    gv.collapsed = collapsed;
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
        // Row children: [titleLbl, instanceVol]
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

void MediaTab::refreshGroup(Renderer& renderer, std::size_t groupIdx, const MprisPlayerInfo& rep) {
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

  // Master volume slider: use the representative's volume (or average).
  if (g.masterVolume != nullptr && !g.masterVolume->dragging()) {
    g.masterVolume->setValue(rep.volume);
  }

  // Update each instance row.
  std::size_t playerIdx = 0;
  for (std::size_t i = 0; i < g.instanceBusNames.size(); ++i) {
    const auto& busName = g.instanceBusNames[i];
    const MprisPlayerInfo* player = nullptr;
    for (std::size_t j = playerIdx; j < /* players.size() */ 0; ++j) {
      // We don't have the players list here; look up by busName.
      if (auto it = m_mpris->players().find(busName); it != m_mpris->players().end()) {
        player = &it->second;
        playerIdx = j + 1;
        break;
      }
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

std::unique_ptr<Flex> MediaTab::create() {
  const float scale = contentScale();

  if (m_config != nullptr) {
    m_showVisualizer = m_config->config().controlCenter.mediaTab.showVisualizer;
  }

  auto tab = ui::row({
      .out = &m_rootLayout,
      .align = FlexAlign::Stretch,
      .gap = Style::spaceMd * scale,
  });

  auto mediaColumn = ui::column({
      .out = &m_mediaColumn,
      .align = FlexAlign::Stretch,
      .gap = Style::spaceMd * scale,
      .flexGrow = 4.0F,
  });

  // Player menu button (switch active player).
  auto nowHeader = ui::row(
      {.align = FlexAlign::Center,
       .justify = FlexJustify::SpaceBetween,
       .gap = Style::spaceSm * scale,
       .minHeight = Style::controlHeightSm * scale},
      ui::label({
          .text = i18n::tr("control-center.media.now-playing"),
          .fontSize = Style::fontSizeTitle * scale,
          .fontWeight = FontWeight::Bold,
          .color = colorSpecFromRole(ColorRole::OnSurface),
          .flexGrow = 1.0F,
      }),
      ui::button({
          .out = &m_playerMenuButton,
          .glyph = "headphones",
          .glyphSize = Style::fontSizeBody * scale,
          .enabled = false,
          .variant = ButtonVariant::Ghost,
          .minWidth = Style::controlHeightSm * scale,
          .minHeight = Style::controlHeightSm * scale,
          .padding = Style::spaceXs * scale,
          .onClick = [this] {
            if (m_playerBusNames.empty()) {
              return;
            }
            if (m_playerMenuPopup != nullptr && m_playerMenuPopup->isOpen()) {
              m_playerMenuPopup->close();
              PanelManager::instance().clearActivePopup();
            } else {
              openPlayerMenu();
            }
          },
      })
  );
  mediaColumn->addChild(std::move(nowHeader));

  // Groups container — one collapsible card per app-identity group.
  auto groupsContainer = ui::column({
      .out = &m_groupsContainer,
      .align = FlexAlign::Stretch,
      .gap = Style::spaceSm * scale,
      .flexGrow = 1.0F,
  });
  mediaColumn->addChild(std::move(groupsContainer));

  // Empty state (shown when no players).
  auto emptyState = ui::column(ui::FlexProps{
      .out = &m_emptyState,
      .align = FlexAlign::Center,
      .justify = FlexJustify::Center,
      .gap = Style::spaceSm * scale,
  });
  auto emptyLbl = ui::label({
      .out = &m_emptyLabel,
      .text = i18n::tr("control-center.media.nothing-playing"),
      .fontSize = Style::fontSizeBody * scale,
      .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
  });
  emptyState->addChild(std::move(emptyLbl));
  mediaColumn->addChild(std::move(emptyState));

  auto visualizerColumn = ui::column({
      .out = &m_visualizerColumn,
      .align = FlexAlign::Stretch,
      .gap = Style::spaceMd * scale,
      .clipChildren = true,
      .flexGrow = 2.0F,
      .configure = [scale, opacity = panelCardOpacity()](Flex& column) {
        applySectionCardStyle(column, scale, opacity);
      },
  });

  auto visualizerBody = ui::row(ui::FlexProps{
      .out = &m_visualizerBody,
      .align = FlexAlign::Stretch,
      .justify = FlexJustify::Start,
      .fillWidth = true,
      .flexGrow = 1.0F,
  });

  auto visualizerSpectrum = std::make_unique<AudioVisualizer>();
  visualizerSpectrum->setGradient(colorForRole(ColorRole::Secondary), colorForRole(ColorRole::Tertiary));
  visualizerSpectrum->setOrientation(AudioSpectrumOrientation::Vertical);
  visualizerSpectrum->setMirrored(true);
  visualizerSpectrum->setCentered(true);
  visualizerSpectrum->setValues(std::vector<float>(kVisualizerBandCount, 0.0F));
  visualizerSpectrum->tick(0.0F);
  visualizerSpectrum->setFlexGrow(1.0F);
  m_visualizerSpectrum = visualizerSpectrum.get();
  visualizerBody->addChild(std::move(visualizerSpectrum));
  visualizerColumn->addChild(std::move(visualizerBody));
  visualizerColumn->setVisible(m_showVisualizer);

  tab->addChild(std::move(mediaColumn));
  tab->addChild(std::move(visualizerColumn));

  if (m_wayland != nullptr && m_renderContext != nullptr) {
    m_playerMenuPopup = std::make_unique<ContextMenuPopup>(*m_wayland, *m_renderContext);
    m_playerMenuPopup->setOnActivate([this](const ContextMenuControlEntry& entry) {
      const std::weak_ptr<void> aliveGuard = m_aliveGuard;
      DeferredCall::callLater([this, aliveGuard, entry] {
        if (aliveGuard.expired() || m_mpris == nullptr) {
          return;
        }
        if (entry.id == 0) {
          m_mpris->clearPinnedPlayerPreference();
        } else {
          const auto idx = static_cast<std::size_t>(entry.id - 1);
          if (idx < m_playerBusNames.size()) {
            m_mpris->setPinnedPlayerPreference(m_playerBusNames[idx]);
          }
        }
        PanelManager::instance().refresh();
      });
    });
  }

  return tab;
}

std::unique_ptr<Flex> MediaTab::createHeaderActions() {
  const float scale = contentScale();
  if (m_config != nullptr) {
    m_showVisualizer = m_config->config().controlCenter.mediaTab.showVisualizer;
  }
  return ui::row(
      {
          .align = FlexAlign::Center,
          .gap = Style::spaceSm * scale,
      },
      ui::button({
          .out = &m_toggleVisualizerButton,
          .glyph = m_showVisualizer ? "chart-bar" : "chart-bar-off",
          .selected = m_showVisualizer,
          .tooltip = i18n::tr("control-center.media.toggle-visualizer"),
          .onClick = [this] { toggleVisualizer(); },
          .configure = [scale](Button& button) { panel_button_style::configureHeaderIconButton(button, scale); },
      })
  );
}

void MediaTab::doLayout(Renderer& renderer, float contentWidth, float bodyHeight) {
  if (m_rootLayout == nullptr || m_mediaColumn == nullptr || m_groupsContainer == nullptr) {
    return;
  }

  m_rootLayout->setSize(contentWidth, bodyHeight);
  m_rootLayout->layout(renderer);

  const float cardInnerWidth =
      std::max(0.0F, m_mediaColumn->width() - (m_mediaColumn->paddingLeft() + m_mediaColumn->paddingRight()));
  const float mediaWidth = std::max(cardInnerWidth, 1.0F);
  m_groupsContainer->setSize(mediaWidth, 0.0F);
  m_groupsContainer->layout(renderer);

  // Layout each group card.
  for (auto& g : m_groups) {
    if (g.card != nullptr) {
      g.card->setSize(mediaWidth, 0.0F);
      g.card->layout(renderer);
    }
  }

  if (m_emptyState != nullptr) {
    m_emptyState->setSize(mediaWidth, 0.0F);
    m_emptyState->layout(renderer);
  }

  if (m_showVisualizer && m_visualizerBody != nullptr && m_visualizerSpectrum != nullptr) {
    const float bodyWidth = std::max(
        0.0F, m_visualizerBody->width() - (m_visualizerBody->paddingLeft() + m_visualizerBody->paddingRight())
    );
    const float bodyHeightAvail = std::max(
        0.0F, m_visualizerBody->height() - (m_visualizerBody->paddingTop() + m_visualizerBody->paddingBottom())
    );
    const float spectrumWidth = std::max(1.0F, bodyWidth);
    const float spectrumHeight = std::max(1.0F, bodyHeightAvail);
    m_visualizerSpectrum->setSize(spectrumWidth, spectrumHeight);
    m_visualizerBody->layout(renderer);
  }
}

void MediaTab::doUpdate(Renderer& renderer) {
  if (!m_active) {
    m_progressTimer.stop();
    return;
  }
  if (m_showVisualizer
      && m_visualizerSpectrum != nullptr
      && m_spectrum != nullptr
      && m_spectrumListenerId != 0
      && (!m_spectrum->idle() || !m_visualizerSpectrum->converged())) {
    m_visualizerSpectrum->setValues(m_spectrum->values(m_spectrumListenerId));
  }

  const auto now = std::chrono::steady_clock::now();
  const bool hasPendingSeek = m_pendingSeekUs >= 0 && now < m_pendingSeekUntil;
  const bool withinProgressSettle =
      m_progressSettleUntil != std::chrono::steady_clock::time_point{} && now < m_progressSettleUntil;

  if (hasPendingSeek || withinProgressSettle) {
    if (!m_progressTimer.active()) {
      m_progressTimer.startRepeating(std::chrono::milliseconds(1000), [this] {
        if (!m_active) {
          return;
        }
        PanelManager::instance().requestUpdateOnly();
        PanelManager::instance().requestRedraw();
      });
    }
  } else {
    m_progressTimer.stop();
  }

  refresh(renderer);
}

void MediaTab::onFrameTick(float deltaMs, Renderer& /*renderer*/) {
  if (!m_active || !m_showVisualizer) {
    return;
  }

  if (m_visualizerSpectrum != nullptr) {
    if (m_spectrum != nullptr
        && m_spectrumListenerId != 0
        && (!m_spectrum->idle() || !m_visualizerSpectrum->converged())) {
      m_visualizerSpectrum->setValues(m_spectrum->values(m_spectrumListenerId));
    }

    m_visualizerSpectrum->advance(deltaMs, m_spectrum != nullptr && !m_spectrum->idle());
  }
}

void MediaTab::setActive(bool active) {
  const bool becameActive = active && !m_active;
  m_active = active;
  updateSpectrumSubscription();
  if (!active) {
    m_progressTimer.stop();
    m_positionSampleAt = {};
    m_positionTrackSignature.clear();
    m_progressSettleUntil = {};
    m_nextRealtimeUpdateAt = {};
    m_lastRealtimeMprisPollAt = {};
  }
  if (becameActive && m_mpris != nullptr) {
    m_positionSampleAt = {};
  }
}

void MediaTab::onClose() {
  m_progressTimer.stop();
  if (m_spectrum != nullptr && m_spectrumListenerId != 0) {
    m_spectrum->removeChangeListener(m_spectrumListenerId);
    m_spectrumListenerId = 0;
  }
  m_active = false;
  m_rootLayout = nullptr;
  m_mediaColumn = nullptr;
  m_groupsContainer = nullptr;
  m_visualizerColumn = nullptr;
  m_visualizerBody = nullptr;
  m_visualizerSpectrum = nullptr;
  m_toggleVisualizerButton = nullptr;
  m_emptyState = nullptr;
  m_emptyLabel = nullptr;
  m_playerMenuButton = nullptr;
  if (m_playerMenuPopup != nullptr) {
    PanelManager::instance().clearActivePopup();
    m_playerMenuPopup->close();
  }
  m_playerMenuOpen = false;
  m_groups.clear();
  m_lastArtPath.clear();
  m_lastBusName.clear();
  m_lastPlaybackStatus.clear();
  m_lastLoopStatus.clear();
  m_lastShuffle = false;
  m_playerBusNames.clear();
  m_lastActiveSnapshot.reset();
  m_pendingSeekBusName.clear();
  m_pendingSeekUs = -1;
  m_progressSettleUntil = {};
  m_positionTrackSignature.clear();
  m_nextRealtimeUpdateAt = {};
  m_lastRealtimeMprisPollAt = {};
}

bool MediaTab::dismissTransientUi() {
  if (m_playerMenuPopup == nullptr || !m_playerMenuPopup->isOpen()) {
    return false;
  }
  m_playerMenuPopup->close();
  PanelManager::instance().clearActivePopup();
  return true;
}

void MediaTab::clearArt(Renderer& renderer) {
  // No artwork in new design.
}

void MediaTab::commitPendingSeek(double valueSeconds) {
  if (m_mpris == nullptr) {
    return;
  }

  const auto targetUs = static_cast<std::int64_t>(std::llround(valueSeconds * 1000000.0));
  const auto now = std::chrono::steady_clock::now();
  m_positionUs = targetUs;
  m_positionSampleAt = now;
  const auto active = m_mpris->activePlayer();
  const std::string seekBusName =
      active.has_value() ? active->busName : (!m_positionBusName.empty() ? m_positionBusName : std::string{});
  m_pendingSeekBusName = seekBusName;
  m_pendingSeekUs = targetUs;
  m_pendingSeekUntil = now + kPendingSeekTimeout;
  m_progressSettleUntil = now + kProgressSettleHold;

  const std::weak_ptr<void> aliveGuard = m_aliveGuard;
  DeferredCall::callLater([this, aliveGuard, seekBusName, targetUs] {
    if (aliveGuard.expired() || m_mpris == nullptr) {
      return;
    }
    if (!seekBusName.empty()) {
      m_mpris->setPosition(seekBusName, targetUs);
    } else {
      m_mpris->setPositionActive(targetUs);
    }
    PanelManager::instance().refresh();
  });
}

void MediaTab::refresh(Renderer& renderer) {
  std::vector<MprisPlayerInfo> players;
  std::optional<MprisPlayerInfo> active;
  const auto now = std::chrono::steady_clock::now();
  if (m_mpris != nullptr) {
    players = m_mpris->listPlayers();
    active = m_mpris->activePlayer();
  }

  if (!active.has_value() && m_lastActiveSnapshot.has_value() && now - m_lastActiveSeenAt <= kNoActivePlayerGrace) {
    active = m_lastActiveSnapshot;
  }

  if (m_playerMenuButton != nullptr) {
    const auto pinnedBusName = m_mpris != nullptr ? m_mpris->pinnedPlayerPreference() : std::nullopt;
    std::vector<std::string> playerBusNames;
    playerBusNames.reserve(players.size());
    for (const auto& player : players) {
      playerBusNames.push_back(player.busName);
    }
    m_playerBusNames = std::move(playerBusNames);
    m_playerMenuButton->setEnabled(!m_playerBusNames.empty());
    m_playerMenuButton->setVariant(!m_playerBusNames.empty() ? ButtonVariant::Ghost : ButtonVariant::Default);
    if (m_playerBusNames.empty() && m_playerMenuPopup != nullptr && m_playerMenuPopup->isOpen()) {
      m_playerMenuPopup->close();
      PanelManager::instance().clearActivePopup();
    }
  }

  // Show empty state when there are no players.
  const bool noPlayers = players.empty();
  if (m_emptyState != nullptr) {
    m_emptyState->setVisible(noPlayers);
  }
  if (m_emptyLabel != nullptr && noPlayers) {
    m_emptyLabel->setText(i18n::tr("control-center.media.nothing-playing"));
  }

  if (noPlayers) {
    m_pendingSeekBusName.clear();
    m_pendingSeekUs = -1;
    m_progressSettleUntil = {};
    m_lastActiveSnapshot.reset();
    m_positionBusName.clear();
    m_positionTrackId.clear();
    m_positionTrackSignature.clear();
    m_positionUs = 0;
    m_lastTrackLengthUs = 0;
    m_positionSampleAt = {};
    return;
  }

  // Rebuild groups if the group structure changed.
  bool needsRebuild = m_groups.size() != groupsCountByIdentity(players);
  if (!needsRebuild) {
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
    // Find the representative player for this group by matching busName.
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

  // Progress tracking: only for the globally active player.
  if (active.has_value()) {
    const auto& player = *active;
    m_lastActiveSnapshot = player;
    m_lastActiveSeenAt = now;
    const std::string trackSignature = std::format(
        "{}\n{}\n{}\n{}\n{}", player.trackId, player.title, joinArtists(player.artists), player.album, player.sourceUrl
    );
    std::int64_t livePositionUs = player.positionUs;
    if (player.lengthUs > 0) {
      livePositionUs = std::clamp<std::int64_t>(livePositionUs, 0, player.lengthUs);
    } else {
      livePositionUs = std::max<std::int64_t>(0, livePositionUs);
    }

    if (m_positionBusName == player.busName
        && !m_positionTrackSignature.empty()
        && m_positionTrackSignature != trackSignature) {
      m_pendingSeekBusName.clear();
      m_pendingSeekUs = -1;
      m_progressSettleUntil = {};
    }
    const bool pendingMatchesPlayer = m_pendingSeekBusName.empty() || m_pendingSeekBusName == player.busName;
    const bool seekArrived = pendingMatchesPlayer
        && m_pendingSeekUs >= 0
        && std::llabs(livePositionUs - m_pendingSeekUs) <= kSeekArrivedToleranceUs
        && (m_pendingSeekUs <= kSeekNearZeroUs
            || livePositionUs > kSeekNearZeroUs
            || livePositionUs >= m_pendingSeekUs - kSeekArrivedToleranceUs);
    const bool seekPending = pendingMatchesPlayer && m_pendingSeekUs >= 0 && !seekArrived && now < m_pendingSeekUntil;
    const bool withinProgressSettle =
        m_progressSettleUntil != std::chrono::steady_clock::time_point{} && now < m_progressSettleUntil;
    const bool sameDisplayedTrack = m_positionBusName == player.busName && m_positionTrackSignature == trackSignature;
    const bool withinTransientRegressionWindow = m_positionSampleAt != std::chrono::steady_clock::time_point{}
        && now - m_positionSampleAt <= kTransientPositionRegressionWindow;
    const bool preserveDisplayedPosition = !seekPending
        && sameDisplayedTrack
        && m_lastPlaybackStatus == "Playing"
        && player.playbackStatus == "Playing"
        && m_positionUs >= kTransientPositionRegressionFloorUs
        && livePositionUs <= kTransientPositionRegressionCeilingUs
        && livePositionUs + kTransientPositionRegressionDeltaUs < m_positionUs
        && withinTransientRegressionWindow;
    if (preserveDisplayedPosition) {
      livePositionUs = m_positionUs;
    }

    std::int64_t displayPositionUs = livePositionUs;
    if (seekPending) {
      displayPositionUs = m_pendingSeekUs;
    } else if (
        (withinProgressSettle && livePositionUs + kTransientPositionRegressionDeltaUs < m_positionUs)
        || preserveDisplayedPosition
    ) {
      displayPositionUs = m_positionUs;
    }

    m_positionBusName = player.busName;
    m_positionTrackId = player.trackId;
    m_positionTrackSignature = trackSignature;
    m_positionUs = displayPositionUs;
    m_positionSampleAt = now;

    if (seekArrived) {
      m_pendingSeekBusName.clear();
      m_pendingSeekUs = -1;
    }

    m_lastTrackLengthUs = player.lengthUs > 0 ? player.lengthUs : m_lastTrackLengthUs;
    m_lastPlaybackStatus = player.playbackStatus;
    m_lastLoopStatus = player.loopStatus;
    m_lastShuffle = player.shuffle;
  }
}

void MediaTab::toggleVisualizer() {
  m_showVisualizer = !m_showVisualizer;
  if (m_config != nullptr) {
    m_config->setOverride({"control_center", "media", "show_visualizer"}, m_showVisualizer);
  }
  if (m_toggleVisualizerButton != nullptr) {
    m_toggleVisualizerButton->setGlyph(m_showVisualizer ? "chart-bar" : "chart-bar-off");
    m_toggleVisualizerButton->setSelected(m_showVisualizer);
  }
  if (m_visualizerColumn != nullptr) {
    m_visualizerColumn->setVisible(m_showVisualizer);
  }
  updateSpectrumSubscription();
}

void MediaTab::updateSpectrumSubscription() {
  if (m_spectrum == nullptr) {
    return;
  }
  const bool shouldSubscribe = m_active && m_showVisualizer;
  if (shouldSubscribe && m_spectrumListenerId == 0) {
    m_spectrumListenerId = m_spectrum->addChangeListener(kVisualizerBandCount, [this] {
      if (!m_active || !m_showVisualizer || m_spectrum->idle()) {
        return;
      }
      PanelManager::instance().requestFrameTick();
    });
  } else if (!shouldSubscribe && m_spectrumListenerId != 0) {
    m_spectrum->removeChangeListener(m_spectrumListenerId);
    m_spectrumListenerId = 0;
  }
}

// Count distinct app identities among players.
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
