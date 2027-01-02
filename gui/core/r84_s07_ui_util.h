// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "board_panel.h"
#include "board_panel_registry.h"
#include "r8_bus_vrm.h"
#include "r8_hw_transport.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace octool { namespace core {

// ============================================================================
// 0. Execution Policy, Shared Geometry & S07 Inventory / Registry Export
// ============================================================================

enum class R84S07Mode {
    SafeHardwareMode,   // Default: fixes all UB/crash/OOB/timeout/exit(0)/CPU-ID bugs
    FaithfulElfReplay   // Opt-in test/capture witness reproducing original ELF quirks safely
};

struct R84Point2D {
    double x;
    double y;
    R84Point2D(double px = 0.0, double py = 0.0) : x(px), y(py) {}
};

struct R84IntPoint {
    int x;
    int y;
    R84IntPoint(int px = 0, int py = 0) : x(px), y(py) {}
};

struct R84Rect2D {
    double x;
    double y;
    double width;
    double height;
    R84Rect2D(double rx = 0.0, double ry = 0.0, double rw = 0.0, double rh = 0.0)
        : x(rx), y(ry), width(rw), height(rh) {}
};

struct R84ColorRgb {
    std::uint8_t r;
    std::uint8_t g;
    std::uint8_t b;
    bool valid;
    R84ColorRgb(std::uint8_t red = 0, std::uint8_t green = 0,
                std::uint8_t blue = 0, bool isValid = true)
        : r(red), g(green), b(blue), valid(isValid) {}
};

struct R84S07ClassInventoryEntry {
    const char *className;
    const char *superClass;
    bool isQObject;
    std::uint32_t elfSizeOf;
    const char *primaryCtorVa;
    const char *actionName;     // nullptr if helper/internal/thread
    const char *safetySummary;
};

// Authoritative 18-entry S07 catalog (16 Qt classes + 2 non-QObject helpers).
const std::vector<R84S07ClassInventoryEntry> &r84S07ClassInventory();

// Modular offline capture registry hook (by value, matching board_panel.cpp::findR8PanelAction).
PanelActionTable r84S07Actions();

// ============================================================================
// 1. FontControlWidget (actionFont_Size, 0x501fa0 / applyFontSize 0x502280)
// ============================================================================

struct R84FontSpec {
    std::string family;
    int pointSize;
    int weight;         // 400 = Normal, 700 = Bold
    bool italic;
    bool monospace;

    R84FontSpec(const std::string &fam = "Sans Serif",
                int pt = 10,
                int w = 400,
                bool it = false,
                bool mono = false)
        : family(fam), pointSize(pt), weight(w), italic(it), monospace(mono) {}
};

struct R84WidgetFontState {
    std::string widgetId;
    R84FontSpec font;
    unsigned geometryUpdates;
    unsigned repaints;

    R84WidgetFontState(const std::string &id = std::string(),
                       const R84FontSpec &f = R84FontSpec())
        : widgetId(id), font(f), geometryUpdates(0), repaints(0) {}
};

struct R84FontApplyResult {
    int error;
    bool applied;
    bool clamped;
    bool preservedWidgetFamilies;
    int requestedPointSize;
    int appliedPointSize;
    unsigned widgetsUpdated;
    unsigned stylesheetRefreshes;
    std::string feedback;

    R84FontApplyResult()
        : error(0),
          applied(false),
          clamped(false),
          preservedWidgetFamilies(true),
          requestedPointSize(0),
          appliedPointSize(0),
          widgetsUpdated(0),
          stylesheetRefreshes(0) {}
};

class R84FontControlModel {
public:
    static const int kDefaultPointSize = 10;
    static const int kMinSafePointSize = 6;
    static const int kMaxSafePointSize = 48;

    explicit R84FontControlModel(const R84FontSpec &appFont = R84FontSpec(),
                                 const std::string &styleSheet = std::string());

    const std::string &inputText() const { return inputText_; }
    const std::string &applyButtonText() const { return applyButtonText_; }
    const R84FontSpec &appFont() const { return appFont_; }
    const std::string &styleSheet() const { return styleSheet_; }
    unsigned stylesheetRefreshCount() const { return stylesheetRefreshCount_; }

    void registerWidget(const R84WidgetFontState &widget);
    const std::vector<R84WidgetFontState> &widgets() const { return widgets_; }

    // R8 New-ELF behavior (0x502280): mutates ONLY pointSize on each widget's
    // existing font, preserving family/weight/italic/monospace, then refreshes stylesheet.
    // SafeHardwareMode enforces [kMinSafePointSize, kMaxSafePointSize] (rejecting with -ERANGE
    // unless clampOutOfRange is true); FaithfulElfReplay accepts any integer > 0.
    R84FontApplyResult applyFontSize(const std::string &text,
                                     R84S07Mode mode = R84S07Mode::SafeHardwareMode,
                                     bool clampOutOfRange = false);

    // Witness helper modeling the Old-ELF (0x4ef790) regression where widget->setFont(appFont)
    // clobbered monospace/weight/family on all widgets.
    R84FontApplyResult applyFontSizeOldElfWitness(const std::string &text);

private:
    R84FontSpec appFont_;
    std::string styleSheet_;
    std::string inputText_;
    std::string applyButtonText_;
    unsigned stylesheetRefreshCount_;
    std::vector<R84WidgetFontState> widgets_;
};

// ============================================================================
// 2. Chart, Callout (Helper) & GraphicsLineItem (Helper)
// ============================================================================

struct R84AxisModel {
    std::string title;
    double minVal;
    double maxVal;
    int tickCount;
    bool visible;

    R84AxisModel(const std::string &t = std::string(),
                 double lo = 0.0,
                 double hi = 10.0,
                 int ticks = 5,
                 bool vis = true)
        : title(t), minVal(lo), maxVal(hi), tickCount(ticks), visible(vis) {}
};

struct R84SeriesModel {
    std::string name;
    bool visible;
    std::vector<R84Point2D> points;

    R84SeriesModel(const std::string &n = std::string(), bool vis = true)
        : name(n), visible(vis) {}
};

struct R84ChartGroup {
    R84SeriesModel s1;
    R84SeriesModel s2;
    R84SeriesModel l1;
    R84SeriesModel l2;
    R84AxisModel axis1;
    R84AxisModel axis2;
    double d1;
    double d2;

    R84ChartGroup() : d1(1.0), d2(1.0) {}
};

struct R84ChartTeardownAudit {
    unsigned leakedAxis2Count;
    unsigned leakedD2Count;
    bool leakedTitles;
    bool allOwnedResourcesFreed;

    R84ChartTeardownAudit()
        : leakedAxis2Count(0),
          leakedD2Count(0),
          leakedTitles(false),
          allOwnedResourcesFreed(true) {}
};

// Headless model of QtCharts::QChart subclass Chart (sizeof 0x248, 8 channel groups 0..7).
class R84ChartModel {
public:
    static const std::size_t kGroupCount = 8;

    R84ChartModel();

    const std::string &title() const { return title_; }
    void setTitle(const std::string &t) { title_ = t; }
    int theme() const { return theme_; }
    void setTheme(int themeId) { theme_ = themeId; }
    bool dropShadowEnabled() const { return dropShadowEnabled_; }
    void setDropShadowEnabled(bool v) { dropShadowEnabled_ = v; }

    double xCursor() const { return x_; }
    double xStep() const { return step_; }
    double yInitial() const { return y_; }
    void setXCursor(double x) { x_ = x; }
    void setXStep(double s) { step_ = s; }

    const std::vector<std::string> &titles() const { return titles_; }
    void setTitles(const std::vector<std::string> &t, bool reparented = true) {
        titles_ = t;
        titlesReparented_ = reparented;
    }

    R84ChartGroup &group(std::size_t idx);
    const R84ChartGroup &group(std::size_t idx) const;

    // Live observer token for non-owning Callout attachment (never deleted by Callout).
    std::shared_ptr<int> lifetimeToken() const { return lifetimeToken_; }

    // Audits teardown safety: SafeHardwareMode frees all 8 groups (0 leaks);
    // FaithfulElfReplay reports the exact ~Chart() (0x7563e0) leak witness (7 axis2 + 7 d2).
    R84ChartTeardownAudit auditTeardown(R84S07Mode mode) const;

private:
    std::string title_;
    int theme_;
    bool dropShadowEnabled_;
    double x_;
    double step_;
    double y_;
    std::vector<std::string> titles_;
    bool titlesReparented_;
    std::array<R84ChartGroup, kGroupCount> groups_;
    std::shared_ptr<int> lifetimeToken_;
};

struct R84CalloutTeardownAudit {
    bool chartStillAlive;
    bool seriesStillAlive;
    bool uafAvoided;
    bool doubleFreeAvoided;
    bool legacyWouldDestroyChart;
    bool legacyWouldDestroySeries;

    R84CalloutTeardownAudit()
        : chartStillAlive(true),
          seriesStillAlive(true),
          uafAvoided(true),
          doubleFreeAvoided(true),
          legacyWouldDestroyChart(false),
          legacyWouldDestroySeries(false) {}
};

// Headless model of non-QObject helper Callout (sizeof 0x88, 0x755700 / ~Callout 0x755660).
// Fixes CRITICAL ~Callout() UAF/double-free by storing non-owning weak observer tokens.
class R84CalloutModel {
public:
    static const double kWrapBoxSize;
    static const double kPaddingPx;
    static const double kDefaultZValue;

    R84CalloutModel();
    R84CalloutModel(const std::weak_ptr<int> &chartToken,
                    const std::weak_ptr<int> &seriesToken,
                    std::size_t seriesIndex = 0);

    void bindChart(const std::weak_ptr<int> &chartToken) { chartToken_ = chartToken; }
    void bindSeries(const std::weak_ptr<int> &seriesToken, std::size_t seriesIndex) {
        seriesToken_ = seriesToken;
        seriesIndex_ = seriesIndex;
    }

    void setText(const std::string &text);
    void setAnchor(const R84Point2D &anchor);
    void setVisible(bool vis) { visible_ = vis; }
    void updateGeometry();
    void beginDrag(const R84Point2D &scenePos);
    void dragTo(const R84Point2D &scenePos);
    void endDrag();

    const std::string &text() const { return text_; }
    const R84Rect2D &textRect() const { return textRect_; }
    const R84Rect2D &boundingRect() const { return rect_; }
    const R84Point2D &anchor() const { return anchor_; }
    const R84Point2D &position() const { return position_; }
    double zValue() const { return zValue_; }
    bool visible() const { return visible_; }
    bool dragging() const { return dragging_; }
    std::size_t seriesIndex() const { return seriesIndex_; }
    bool hasLiveChart() const { return !chartToken_.expired(); }
    bool hasLiveSeries() const { return !seriesToken_.expired(); }

    // Destroys Callout state safely without touching chart/series ownership.
    // FaithfulElfReplay reports legacyWouldDestroyChart/Series without invoking UB.
    R84CalloutTeardownAudit destroyCallout(R84S07Mode mode);

private:
    std::string text_;
    R84Rect2D textRect_;
    R84Rect2D rect_;
    R84Point2D anchor_;
    R84Point2D position_;
    R84Point2D dragOffset_;
    R84FontSpec font_;
    double zValue_;
    bool visible_;
    bool dragging_;
    std::size_t seriesIndex_;
    std::weak_ptr<int> chartToken_;
    std::weak_ptr<int> seriesToken_;
};

// Headless model of non-QObject helper GraphicsLineItem (sizeof 0x10, 0x82e790).
// Preserves the exact non-standard ELF parameter order (x1, x2, y1, y2) -> (x1, y1)-(x2, y2).
struct R84GraphicsLineItem {
    R84Point2D p1;
    R84Point2D p2;
    R84ColorRgb penColor;
    double penWidth;
    bool visible;

    R84GraphicsLineItem()
        : p1(0.0, 0.0), p2(0.0, 0.0), penColor(255, 255, 255, true), penWidth(1.0), visible(true) {}
};

// Exact ELF ctor parameter order: (penColor, penWidth, x1, x2, y1, y2).
R84GraphicsLineItem makeGraphicsLineItem(const R84ColorRgb &penColor,
                                         double penWidth,
                                         double x1,
                                         double x2,
                                         double y1,
                                         double y2);

// ============================================================================
// 3. Plot_2, GraphicsView, Plot_3, GraphicsView2 & Graphics_view_zoom
// ============================================================================

enum class R84ViewportUpdateMode {
    SmartViewportUpdate,
    FullViewportUpdate
};

struct R84PlotTeardownAudit {
    bool uninitMember38Guarded;
    bool leakedLastPos;
    bool legacyWouldDeleteUninitPtr38;

    R84PlotTeardownAudit()
        : uninitMember38Guarded(true),
          leakedLastPos(false),
          legacyWouldDeleteUninitPtr38(false) {}
};

// Headless model of GraphicsView (sizeof 0x50; fixes ~GraphicsView QPoint* leak).
class R84GraphicsViewModel {
public:
    static const double kWheelZoomInFactor;
    static const double kWheelZoomOutFactor;

    R84GraphicsViewModel();

    void onWheel(int delta, R84S07Mode mode = R84S07Mode::SafeHardwareMode);
    void onMousePress(double localX, double localY);
    void onMouseMove(double localX, double localY);

    R84IntPoint lastPos() const { return lastPos_; }
    double scaleX() const { return scaleX_; }
    double scaleY() const { return scaleY_; }
    unsigned mouseMovedSignals() const { return mouseMovedSignals_; }
    unsigned mousePressedSignals() const { return mousePressedSignals_; }
    bool baseHandlerForwarded() const { return baseHandlerForwarded_; }

    R84PlotTeardownAudit auditTeardown(R84S07Mode mode) const;

private:
    R84IntPoint lastPos_;   // Stored by value (eliminates QPoint* heap leak at +0x40)
    double scaleX_;
    double scaleY_;
    unsigned mouseMovedSignals_;
    unsigned mousePressedSignals_;
    bool baseHandlerForwarded_;
};

// Headless model of Plot_2 (sizeof 0x40; fixes ~Plot_2 uninit [+0x38] delete).
class R84Plot2Model {
public:
    static const unsigned kFrameStyleStyledPanelSunken = 0x36u;

    R84Plot2Model();

    unsigned frameStyle() const { return frameStyle_; }
    bool antialiasing() const { return antialiasing_; }
    bool dontSavePainterState() const { return dontSavePainterState_; }
    R84ViewportUpdateMode viewportUpdateMode() const { return viewportUpdateMode_; }
    bool anchorUnderMouse() const { return anchorUnderMouse_; }
    const R84Rect2D &sceneRect() const { return sceneRect_; }
    void setSceneRect(const R84Rect2D &r) { sceneRect_ = r; }

    R84GraphicsViewModel &view() { return view_; }
    const R84GraphicsViewModel &view() const { return view_; }

    R84PlotTeardownAudit auditTeardown(R84S07Mode mode) const;

private:
    unsigned frameStyle_;
    bool antialiasing_;
    bool dontSavePainterState_;
    R84ViewportUpdateMode viewportUpdateMode_;
    bool anchorUnderMouse_;
    R84Rect2D sceneRect_;
    void *auxiliaryPtr38_;  // Always explicitly zero-initialized (fixes UB delete)
    R84GraphicsViewModel view_;
};

enum class R84View2Signal {
    MouseMoved,
    MousePressed,
    MousePressedRightButton,
    MouseReleasedRightButton
};

// Headless model of GraphicsView2 (sizeof 0x50; fixes missing right-button signals & stacking).
class R84GraphicsView2Model {
public:
    R84GraphicsView2Model();

    bool mouseTracking() const { return mouseTracking_; }
    bool viewportMouseTracking() const { return viewportMouseTracking_; }
    void setMouseTracking(bool v) { mouseTracking_ = v; }
    void setViewportMouseTracking(bool v) { viewportMouseTracking_ = v; }

    // Connects a signal; returns 0 on success or -ENOENT in FaithfulElfReplay for
    // MousePressedRightButton / MouseReleasedRightButton (undeclared in 0x1c4d500).
    int connectSignal(R84View2Signal sig,
                      bool deduplicate,
                      R84S07Mode mode = R84S07Mode::SafeHardwareMode);
    void disconnectAll();
    unsigned connectionCount(R84View2Signal sig) const;
    unsigned failedConnectCount() const { return failedConnectCount_; }

    // Emits signal, returning total slot invocations fired (== connectionCount(sig)).
    unsigned onMouseMove(double localX, double localY);
    unsigned onLeftPress(double localX, double localY);
    unsigned onRightPress(double localX, double localY,
                          R84S07Mode mode = R84S07Mode::SafeHardwareMode);
    unsigned onRightRelease(double localX, double localY,
                            R84S07Mode mode = R84S07Mode::SafeHardwareMode);

    R84IntPoint lastPos() const { return lastPos_; }
    unsigned totalInvocations(R84View2Signal sig) const;

private:
    static std::size_t sigIndex(R84View2Signal sig);

    R84IntPoint lastPos_;
    bool mouseTracking_;
    bool viewportMouseTracking_;
    std::array<unsigned, 4> connections_;
    std::array<unsigned, 4> invocations_;
    unsigned failedConnectCount_;
};

// Headless model of Plot_3 (sizeof 0x40; FullViewportUpdate, WA_MouseTracking, fixes ~Plot_3 UB).
class R84Plot3Model {
public:
    static const unsigned kFrameStyleStyledPanelSunken = 0x36u;

    R84Plot3Model();

    unsigned frameStyle() const { return frameStyle_; }
    R84ViewportUpdateMode viewportUpdateMode() const { return viewportUpdateMode_; }
    const R84Rect2D &sceneRect() const { return sceneRect_; }
    void setSceneRect(const R84Rect2D &r) { sceneRect_ = r; }

    R84GraphicsView2Model &view() { return view_; }
    const R84GraphicsView2Model &view() const { return view_; }

    R84PlotTeardownAudit auditTeardown(R84S07Mode mode) const;

private:
    unsigned frameStyle_;
    R84ViewportUpdateMode viewportUpdateMode_;
    R84Rect2D sceneRect_;
    void *auxiliaryPtr38_;  // Always explicitly zero-initialized (fixes UB delete)
    R84GraphicsView2Model view_;
};

// Headless model of Graphics_view_zoom (sizeof 0x50, 0x502490).
class R84GraphicsViewZoomModel {
public:
    static const std::uint32_t kNoModifier = 0u;
    static const std::uint32_t kControlModifier = 0x04000000u;
    static const double kDefaultZoomFactorBase;
    static const double kMouseMoveThresholdPx;
    static const double kMinSafeZoom;
    static const double kMaxSafeZoom;

    explicit R84GraphicsViewZoomModel(double viewportWidth = 1000.0,
                                      double viewportHeight = 800.0);

    void setModifiers(std::uint32_t mods) { modifiers_ = mods; }
    std::uint32_t modifiers() const { return modifiers_; }
    void setZoomFactorBase(double base);
    double zoomFactorBase() const { return zoomFactorBase_; }

    // Returns true if |dx| > 5.0 || |dy| > 5.0 updated the cursor targets.
    bool onMouseMove(const R84Point2D &viewportPos);
    // Returns true if wheel triggered gentle_zoom and emitted zoomed().
    bool onWheel(int angleDelta,
                 bool vertical,
                 std::uint32_t activeModifiers,
                 R84S07Mode mode = R84S07Mode::SafeHardwareMode);
    void gentleZoom(double factor, R84S07Mode mode = R84S07Mode::SafeHardwareMode);

    R84Point2D mapToScene(const R84Point2D &viewportPos) const;
    double scale() const { return scale_; }
    const R84Point2D &centerScene() const { return centerScene_; }
    const R84Point2D &targetViewportPos() const { return targetViewportPos_; }
    const R84Point2D &targetScenePos() const { return targetScenePos_; }
    unsigned zoomedSignalCount() const { return zoomedSignalCount_; }

private:
    std::uint32_t modifiers_;
    double zoomFactorBase_;
    double viewportWidth_;
    double viewportHeight_;
    double scale_;
    R84Point2D centerScene_;
    R84Point2D targetViewportPos_;
    R84Point2D targetScenePos_;
    bool hasTarget_;
    unsigned zoomedSignalCount_;
};

// ============================================================================
// 4. mwindow4, mwindow5, mwindow6 & mwindow7 (Shared Math + Window Models)
// ============================================================================

struct R84CurveBounds {
    double minX;
    double maxX;
    double minY;
    double maxY;
    double spanX;
    double spanY;
    bool valid;

    R84CurveBounds()
        : minX(0.0), maxX(0.0), minY(0.0), maxY(0.0),
          spanX(0.001), spanY(0.001), valid(false) {}
};

R84CurveBounds computeCurveBounds(const std::vector<std::vector<R84Point2D>> &curves,
                                  double minSpan = 0.001);
R84CurveBounds padCurveBounds(const R84CurveBounds &bounds,
                              double padMinX,
                              double padMaxX,
                              double padMinY,
                              double padMaxY,
                              double minSpan = 0.001);
std::array<double, 5> computeFiveTicks(double minVal, double maxVal);
R84Point2D dataToScene(const R84Point2D &data,
                       const R84CurveBounds &bounds,
                       double plotW,
                       double plotH);
R84Point2D sceneToData(const R84Point2D &scene,
                       const R84CurveBounds &bounds,
                       double plotW,
                       double plotH);

// Exact mwindow5/6 check_xy (0x933b30 / 0x93db10): 15.0px proximity -> +15.0 / +40.0.
void checkXyDeoverlap(double &x, double &y, const std::vector<R84Point2D> &existing);

// Exact mwindow5/6 get_x_factor / get_y_factor (0x933c50 / 0x933d30), 0.05 fallback.
double getPiecewiseFactor(double v,
                          const std::vector<double> &breaks,
                          const std::vector<double> &weights,
                          double divisor);

// Exact mwindow5/6 get_rb ratio overload (0x9341d0, q = a / b, 1.0005..1.4).
R84ColorRgb computeHeatmapRatioRb(double a,
                                  double b,
                                  R84S07Mode mode = R84S07Mode::SafeHardwareMode);

// Exact mwindow5/6 get_rb average overload (0x934340, m = 0.5*(a + b), 0.3..0.88).
R84ColorRgb computeHeatmapAvgRb(double a,
                                double b,
                                R84S07Mode mode = R84S07Mode::SafeHardwareMode);

// Fixes mwindow4 rand() % 255 + 3 (256..257 invalid QColor -> black) bug.
R84ColorRgb generateMWindow4Color(std::uint32_t rawRandR,
                                  std::uint32_t rawRandG,
                                  std::uint32_t rawRandB,
                                  R84S07Mode mode = R84S07Mode::SafeHardwareMode);

// Exact 2D BoundedIntersection test of segment against diagonal probe (sx-h, sy-h)-(sx+h, sy+h).
bool segmentIntersectsDiagonalProbe(const R84GraphicsLineItem &seg,
                                    double sx,
                                    double sy,
                                    double halfBox = 2.0);

// Optional explicit witness for legacy process-global _mwindow4..7isClosed collisions.
struct R84LegacyClosedWitness {
    bool mwindow4Closed;
    bool mwindow5Closed;
    bool mwindow6Closed;
    bool mwindow7Closed;

    R84LegacyClosedWitness()
        : mwindow4Closed(false),
          mwindow5Closed(false),
          mwindow6Closed(false),
          mwindow7Closed(false) {}
};

// Headless model of mwindow4 (sizeof 0x168, static multi-curve viewer using Plot_2).
class R84MWindow4Model {
public:
    static const double kBaseWidth;
    static const double kBaseHeight;
    static const double kScaleFactor;

    R84MWindow4Model(const std::vector<std::vector<R84Point2D>> &curves,
                     const std::vector<std::string> &labels,
                     R84S07Mode mode = R84S07Mode::SafeHardwareMode,
                     R84LegacyClosedWitness *legacyWitness = nullptr);

    const std::string &title() const { return title_; }
    const std::string &xLabel() const { return xLabel_; }
    const std::string &yLabel() const { return yLabel_; }
    const std::vector<std::string> &curveNames() const { return curveNames_; }
    const std::vector<R84ColorRgb> &curveColors() const { return curveColors_; }
    const std::vector<std::vector<R84GraphicsLineItem>> &curveSegments() const { return curveSegments_; }
    const R84CurveBounds &bounds() const { return bounds_; }
    const std::array<double, 5> &xTicks() const { return xTicks_; }
    const std::array<double, 5> &yTicks() const { return yTicks_; }
    double plotWidth() const { return plotW_; }
    double plotHeight() const { return plotH_; }
    R84Plot2Model &plot() { return plot_; }
    const R84Plot2Model &plot() const { return plot_; }

    R84Point2D showPos(double sceneX, double sceneY);
    R84Point2D showPos2(double sceneX, double sceneY);
    const std::string &lastReadout() const { return lastReadout_; }

    void close();
    // SafeHardwareMode returns per-instance closed_; FaithfulElfReplay reads legacyWitness if bound.
    bool isClosed() const;

private:
    R84S07Mode mode_;
    R84LegacyClosedWitness *legacyWitness_;
    bool closed_;
    double plotW_;
    double plotH_;
    std::string title_;
    std::string xLabel_;
    std::string yLabel_;
    std::vector<std::string> curveNames_;
    std::vector<R84ColorRgb> curveColors_;
    std::vector<std::vector<R84GraphicsLineItem>> curveSegments_;
    R84CurveBounds bounds_;
    std::array<double, 5> xTicks_;
    std::array<double, 5> yTicks_;
    std::string lastReadout_;
    R84Plot2Model plot_;
};

// Headless model of mwindow5 (sizeof 0x3d0, 9 live markers, Plot_3, 0.9 scale).
class R84MWindow5Model {
public:
    static const std::size_t kMarkerCount = 9;
    static const std::size_t kMaxLiveTracePoints = 65;
    static const double kViewportScale;
    static const double kMarkerDiameter;
    static const double kZeroFallbackX;
    static const double kZeroFallbackY;

    R84MWindow5Model(const std::vector<std::vector<R84Point2D>> &curves,
                     const std::vector<std::string> &labels,
                     bool modeFlag = false,
                     R84S07Mode mode = R84S07Mode::SafeHardwareMode,
                     R84LegacyClosedWitness *legacyWitness = nullptr);

    void onResize(double viewportW, double viewportH);
    void onWheel(int delta);
    void updatePos();
    bool setMarkerDataPosition(std::size_t index, const R84Point2D &dataPt);
    void appendTracePoint(const R84Point2D &dataPt);

    const std::array<R84Point2D, kMarkerCount> &markerScenePositions() const { return markerScene_; }
    const std::vector<R84Point2D> &tracePoints() const { return tracePoints_; }
    const std::string &currentPositionLabel() const { return currentPositionLabel_; }
    bool modeFlag() const { return modeFlag_; }
    bool resizedFlag() const { return resizedFlag_; }
    unsigned updatePosCount() const { return updatePosCount_; }
    double plotWidth() const { return plotW_; }
    double plotHeight() const { return plotH_; }
    const R84CurveBounds &bounds() const { return bounds_; }
    R84Plot3Model &plot() { return plot_; }
    const R84Plot3Model &plot() const { return plot_; }

    void close();
    bool isClosed() const;
    unsigned closedSignalCount() const { return closedSignalCount_; }

private:
    R84S07Mode mode_;
    R84LegacyClosedWitness *legacyWitness_;
    bool modeFlag_;
    bool closed_;
    bool resizedFlag_;
    unsigned closedSignalCount_;
    unsigned updatePosCount_;
    double viewportW_;
    double viewportH_;
    double plotW_;
    double plotH_;
    std::string title_;
    std::string currentPositionLabel_;
    R84CurveBounds bounds_;
    std::array<bool, kMarkerCount> markerActive_;
    std::array<R84Point2D, kMarkerCount> markerData_;
    std::array<R84Point2D, kMarkerCount> markerScene_;
    std::vector<R84Point2D> tracePoints_;
    R84Plot3Model plot_;
};

// Headless model of mwindow6 (sizeof 0x288, 1 live marker, Plot_3, 0.9 scale).
class R84MWindow6Model {
public:
    static const std::size_t kMarkerCount = 1;
    static const std::size_t kMaxLiveTracePoints = 65;
    static const double kViewportScale;
    static const double kMarkerDiameter;
    static const double kZeroFallbackX;
    static const double kZeroFallbackY;

    R84MWindow6Model(const std::vector<std::vector<R84Point2D>> &curves,
                     const std::vector<std::string> &labels,
                     R84S07Mode mode = R84S07Mode::SafeHardwareMode,
                     R84LegacyClosedWitness *legacyWitness = nullptr);

    void onResize(double viewportW, double viewportH);
    void onWheel(int delta);
    void updatePos();
    void setMarkerDataPosition(const R84Point2D &dataPt);
    void appendTracePoint(const R84Point2D &dataPt);

    const R84Point2D &markerScenePosition() const { return markerScene_; }
    const std::vector<R84Point2D> &tracePoints() const { return tracePoints_; }
    unsigned updatePosCount() const { return updatePosCount_; }
    double plotWidth() const { return plotW_; }
    double plotHeight() const { return plotH_; }
    const R84CurveBounds &bounds() const { return bounds_; }
    R84Plot3Model &plot() { return plot_; }
    const R84Plot3Model &plot() const { return plot_; }

    void close();
    bool isClosed() const;
    unsigned closedSignalCount() const { return closedSignalCount_; }

private:
    R84S07Mode mode_;
    R84LegacyClosedWitness *legacyWitness_;
    bool closed_;
    bool markerActive_;
    unsigned closedSignalCount_;
    unsigned updatePosCount_;
    double viewportW_;
    double viewportH_;
    double plotW_;
    double plotH_;
    std::string title_;
    R84CurveBounds bounds_;
    R84Point2D markerData_;
    R84Point2D markerScene_;
    std::vector<R84Point2D> tracePoints_;
    R84Plot3Model plot_;
};

struct R84RightReleaseEvent {
    int curveIndex;
    double startX;
    double startY;
    double endX;
    double endY;

    R84RightReleaseEvent(int idx = -1,
                         double sx = 0.0,
                         double sy = 0.0,
                         double ex = 0.0,
                         double ey = 0.0)
        : curveIndex(idx), startX(sx), startY(sy), endX(ex), endY(ey) {}
};

// Headless model of mwindow7 (sizeof 0x388, interactive multi-curve VF editor).
// Fixes: (1) stacked duplicate signal connections in resizeEvent;
//        (2) broken mousehaspressed_right_button / mousehasreleased_right_button on GraphicsView2;
//        (3) process-global _mwindow7isClosed collision.
class R84MWindow7Model {
public:
    static const double kMarkerDiameter;
    static const double kHitProbeHalfBox;

    R84MWindow7Model(const std::vector<std::vector<R84Point2D>> &curves,
                     const std::vector<std::string> &labels,
                     const std::string &statusInfo,
                     R84S07Mode mode = R84S07Mode::SafeHardwareMode,
                     R84LegacyClosedWitness *legacyWitness = nullptr);

    // Mirrors resizeEvent (0x65f847..0x65f901):
    // SafeHardwareMode connects all 4 signals once (idempotent);
    // FaithfulElfReplay reproduces duplicate stacking & right-button -ENOENT failures.
    int onResize(double viewportW, double viewportH);

    void checkboxClicked(std::size_t curveIdx, bool checked);
    void unselectAll();
    void updatexy(const std::vector<R84Point2D> &dataPoints);
    void updateLines(const std::vector<std::vector<R84Point2D>> &curves);

    // Mouse slots: show_pos (drag move), show_pos2 (left click readout),
    // show_pos3 (right-press hit-test), release_pos (right-release signal).
    void showPos(const R84Point2D &scenePos);
    std::string showPos2(const R84Point2D &scenePos);
    bool showPos3(const R84Point2D &scenePos);
    bool releasePos(const R84Point2D &scenePos, R84RightReleaseEvent *eventOut = nullptr);

    void close();
    bool isClosed() const;
    unsigned closedSignalCount() const { return closedSignalCount_; }

    const std::string &title() const { return title_; }
    const std::string &statusInfo() const { return statusInfo_; }
    const std::vector<bool> &curveVisible() const { return curveVisible_; }
    const std::vector<R84ColorRgb> &curveColors() const { return curveColors_; }
    const std::vector<R84Point2D> &ellipseTopLefts() const { return ellipseTopLefts_; }
    const std::vector<std::vector<R84GraphicsLineItem>> &curveSegments() const { return curveSegments_; }
    const std::vector<R84RightReleaseEvent> &emittedRightReleases() const { return emittedReleases_; }
    bool dragging() const { return dragging_; }
    int dragCurveIndex() const { return dragCurveIndex_; }
    bool dragIndicatorVisible() const { return dragIndicatorVisible_; }
    const R84Point2D &dragIndicatorPos() const { return dragIndicatorPos_; }
    const R84CurveBounds &bounds() const { return bounds_; }
    double plotWidth() const { return plotW_; }
    double plotHeight() const { return plotH_; }

    R84Plot3Model &plot() { return plot_; }
    const R84Plot3Model &plot() const { return plot_; }
    R84GraphicsViewZoomModel &zoom() { return zoom_; }
    const R84GraphicsViewZoomModel &zoom() const { return zoom_; }

private:
    void rebuildSegments(const std::vector<std::vector<R84Point2D>> &curves);

    R84S07Mode mode_;
    R84LegacyClosedWitness *legacyWitness_;
    bool closed_;
    unsigned closedSignalCount_;
    double plotW_;
    double plotH_;
    std::string title_;
    std::string xLabel_;
    std::string yLabel_;
    std::string statusInfo_;
    R84CurveBounds bounds_;
    std::vector<bool> curveVisible_;
    std::vector<R84ColorRgb> curveColors_;
    std::vector<std::vector<R84GraphicsLineItem>> curveSegments_;
    std::vector<R84Point2D> ellipseTopLefts_;
    bool dragging_;
    int dragCurveIndex_;
    R84Point2D dragStartData_;
    bool dragIndicatorVisible_;
    R84Point2D dragIndicatorPos_;
    std::string lastReadout_;
    std::vector<R84RightReleaseEvent> emittedReleases_;
    R84Plot3Model plot_;
    R84GraphicsViewZoomModel zoom_;
};

// ============================================================================
// 5. affinity + Hotkey_Thread + Affinity_Thread1 + Affinity_Thread2
// ============================================================================

struct R84ProcessEntry {
    std::uint32_t pid;
    std::string name;

    R84ProcessEntry(std::uint32_t p = 0, const std::string &n = std::string())
        : pid(p), name(n) {}
};

struct R84CpuMask {
    std::vector<unsigned> cpuIds;
    std::vector<std::uint64_t> maskWords;   // Supports arbitrary logical CPU counts (>64)
};

struct R84ThreadParseResult {
    int error;
    R84CpuMask mask;
    bool legacyOobOverReadAvoided;
    std::string detail;

    R84ThreadParseResult() : error(0), legacyOobOverReadAvoided(true) {}
};

// Safe space-separated thread ID parser replacing raw 32-byte c_str() stack over-read.
// Enforces logicalCpuCount in [1, kR84MaxLogicalCpus] to prevent unbounded heap allocation.
static const unsigned kR84MaxLogicalCpus = 4096u;
R84ThreadParseResult parseThreadIdList(const std::string &text, unsigned logicalCpuCount);

// Injectable Linux /proc + sched_setaffinity contract (zero OS headers in core).
class R84ProcessAffinityBackend {
public:
    virtual ~R84ProcessAffinityBackend() = default;
    virtual int listProcesses(std::vector<R84ProcessEntry> &out) = 0;
    virtual int setProcessAffinity(std::uint32_t pid, const R84CpuMask &mask) = 0;
};

struct R84AffinityApplyResult {
    int error;
    unsigned matchedProcesses;
    unsigned skippedProcesses;
    bool legacyLinuxNoOpStub;
    std::vector<std::uint32_t> updatedPids;
    std::vector<std::uint32_t> resetExemptPids;
    std::string detail;

    R84AffinityApplyResult()
        : error(0),
          matchedProcesses(0),
          skippedProcesses(0),
          legacyLinuxNoOpStub(false) {}
};

enum class R84AffinityPlatform {
    IntelAdlRpl,
    IntelSpr,
    AmdRaphaelTr5
};

// Injectable platform OC hardware sink (used by Affinity_Thread2 alongside R8LowLevelBus & R8VrmController).
class R84AffinityOcSink {
public:
    virtual ~R84AffinityOcSink() = default;
    virtual int writeAdlRplRatio(int ratio, const std::vector<unsigned> &coreLogicalIds) = 0;
    virtual int writeSprRatio(int ratio, const std::vector<unsigned> &coreLogicalIds) = 0;
    virtual int writeAmdRatio(int ratioMHz, int ocvidMv) = 0;
    virtual int writeClockGenBclkFd0(double bclkMhz) = 0;
    virtual int writeClockGenBclkFd1(double bclkMhz) = 0;
    virtual int writeAmdScratch(int scratchIndex, double bclkMhz) = 0;
    // Controller-specific VRM_PARENT::wr_vcore(int mv) hook; return -ENOTSUP to fall back to PMBus Linear16.
    virtual int writeVcoreMv(int targetVcoreMv) {
        (void)targetVcoreMv;
        return -ENOTSUP;
    }
};

// Per-instance RAII replacement for global affinity_amdio pointer (prevents TR5 ES NULL-deref & double-free).
class R84AmdMmioClock {
public:
    virtual ~R84AmdMmioClock() = default;
    virtual int setBclk(double bclkMhz) = 0;
    virtual int getBclk(double &outMhz) = 0;
};

struct R84OcProfileRequest {
    int wparam;         // 7 = CTL+D, 8 = CTL+E, 9 = CTL+F
    bool hasRatio;
    double ratio;       // Target multiplier (e.g. 54.0 -> 5400 MHz on AMD)
    bool hasVcore;
    int vcoreMv;        // Clamped to <= 1850 mV (0x73a)
    bool hasBclk;
    double bclkMhz;

    R84OcProfileRequest()
        : wparam(7),
          hasRatio(false),
          ratio(0.0),
          hasVcore(false),
          vcoreMv(0),
          hasBclk(false),
          bclkMhz(0.0) {}
};

struct R84OcProfileResult {
    int error;
    int appliedRatio;
    double appliedRatioExact;
    int appliedFreqMhz;
    int appliedVcoreMv;
    double appliedBclkMhz;
    bool vcoreClamped;
    bool vcoreBeforeRatio;
    bool tr5NullGuardTriggered;
    std::vector<std::string> opTrace;
    std::string detail;

    R84OcProfileResult()
        : error(0),
          appliedRatio(0),
          appliedRatioExact(0.0),
          appliedFreqMhz(0),
          appliedVcoreMv(0),
          appliedBclkMhz(0.0),
          vcoreClamped(false),
          vcoreBeforeRatio(false),
          tr5NullGuardTriggered(false) {}
};

// Headless model of Hotkey_Thread (sizeof 0x10; cancelable stop/join + Linux stub replay).
class R84HotkeyThreadModel {
public:
    enum class EventKind { NeedAffinity, NeedRatio };
    struct HotkeyEvent {
        EventKind kind;
        int wparam;
        HotkeyEvent(EventKind k = EventKind::NeedAffinity, int wp = 0) : kind(k), wparam(wp) {}
    };

    explicit R84HotkeyThreadModel(R84S07Mode mode = R84S07Mode::SafeHardwareMode);
    ~R84HotkeyThreadModel();

    R84HotkeyThreadModel(const R84HotkeyThreadModel &) = delete;
    R84HotkeyThreadModel &operator=(const R84HotkeyThreadModel &) = delete;

    void start();
    // Enqueues a synthetic hotkey (4/5/6 -> NeedAffinity, 7/8/9 -> NeedRatio).
    // Returns false in FaithfulElfReplay (Linux empty stub at 0x6d0f60).
    bool postHotkey(int wparam);
    void stopAndJoin();
    bool running() const;
    std::vector<HotkeyEvent> drainDispatched();

private:
    void workerLoop();

    R84S07Mode mode_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    bool stopRequested_;
    bool running_;
    std::deque<int> pending_;
    std::vector<HotkeyEvent> dispatched_;
    std::thread worker_;
};

// Headless model of Affinity_Thread1 (sizeof 0x1d0; ALT+D/E/F safe snapshot + sched_setaffinity).
class R84AffinityThread1Model {
public:
    struct JobSnapshot {
        int wparam; // 4 = ALT+D (all), 5 = ALT+E, 6 = ALT+F
        std::string processName;
        std::string altEText;
        std::string altFText;
        unsigned logicalCpuCount;

        JobSnapshot() : wparam(4), logicalCpuCount(1) {}
    };

    R84AffinityThread1Model();
    ~R84AffinityThread1Model();

    R84AffinityThread1Model(const R84AffinityThread1Model &) = delete;
    R84AffinityThread1Model &operator=(const R84AffinityThread1Model &) = delete;

    static R84AffinityApplyResult executeSync(const JobSnapshot &job,
                                              R84ProcessAffinityBackend *backend,
                                              R84S07Mode mode = R84S07Mode::SafeHardwareMode);

    void submitAsync(const JobSnapshot &job,
                     R84ProcessAffinityBackend *backend,
                     R84S07Mode mode = R84S07Mode::SafeHardwareMode);
    R84AffinityApplyResult waitForCompletion();
    void stopAndJoin();

private:
    std::mutex mu_;
    std::condition_variable cv_;
    bool busy_;
    bool hasResult_;
    R84AffinityApplyResult lastResult_;
    std::thread worker_;
};

// Headless model of Affinity_Thread2 (sizeof 0x1d8; CTL+D/E/F live HW OC engine).
class R84AffinityThread2Model {
public:
    static const int kMaxSafeVcoreMv = 1850; // 0x73a
    static const int kAmdSafeOcVidMv = 1450; // 0x5aa
    static const double kSprMailboxMvPerLsb; // 0.9766129 mV/LSB
    static const std::uint32_t kSprMailboxPreserveMask = 0xFFE000FFu;
    static const std::uint32_t kSprMailboxOverrideBit = 0x00100000u;
    static const unsigned kDefaultMaxSprMailboxPolls = 1000u;
    static const std::uint32_t kSprBclkMagic = 0x42430000u; // "BC" << 16
    static const std::uint16_t kSprBclkMagicSignature = 0x4243u;

    struct HardwareContext {
        R84AffinityPlatform platform;
        bool isTr5Es;
        int eclkMode;       // 0 = AMD MMIO, 1 = CG fd1, else CG fd0 + Scratch
        bool vrmAvailable;
        bool bclkAvailable;
        int currentRatio;
        int currentVcoreMv;
        int vrmVoutModeExponent; // PMBus VOUT_MODE Linear16 exponent (default -9 -> 1.953125 mV/LSB)
        bool hasSprPciBdf;  // Must be true with discovered 8086:3252 BDF before PCI 0x80 access
        unsigned sprPciBus;
        unsigned sprPciDevice;
        unsigned sprPciFunction;
        unsigned maxSprMailboxPolls;
        std::uint32_t sprMailboxPollDelayUs;
        std::vector<unsigned> physicalCoreLogicalIds;
        R8LowLevelBus *bus;
        R8VrmController *vrm;
        R84AffinityOcSink *sink;
        R84AmdMmioClock *amdMmio;

        HardwareContext()
            : platform(R84AffinityPlatform::IntelAdlRpl),
              isTr5Es(false),
              eclkMode(0),
              vrmAvailable(true),
              bclkAvailable(true),
              currentRatio(40),
              currentVcoreMv(1200),
              vrmVoutModeExponent(-9),
              hasSprPciBdf(false),
              sprPciBus(0u),
              sprPciDevice(0u),
              sprPciFunction(0u),
              maxSprMailboxPolls(kDefaultMaxSprMailboxPolls),
              sprMailboxPollDelayUs(10u),
              bus(nullptr),
              vrm(nullptr),
              sink(nullptr),
              amdMmio(nullptr) {}
    };

    R84AffinityThread2Model();
    ~R84AffinityThread2Model();

    R84AffinityThread2Model(const R84AffinityThread2Model &) = delete;
    R84AffinityThread2Model &operator=(const R84AffinityThread2Model &) = delete;

    static R84OcProfileResult executeSync(const R84OcProfileRequest &req,
                                          HardwareContext &ctx,
                                          R84S07Mode mode = R84S07Mode::SafeHardwareMode);

    void submitAsync(const R84OcProfileRequest &req,
                     HardwareContext *ctx,
                     R84S07Mode mode = R84S07Mode::SafeHardwareMode);
    // Clean condition-variable wait (fixes affinitywhileloop2 GUI-thread spinlock).
    R84OcProfileResult waitForCompletion();
    void stopAndJoin();

private:
    std::mutex mu_;
    std::condition_variable cv_;
    bool busy_;
    bool hasResult_;
    R84OcProfileResult lastResult_;
    std::thread worker_;
};

// Headless model of affinity widget (sizeof 0x5c8, actionSet_Affinity 0x906330).
// Owns per-instance amdMmio (eliminates global double-free) and cleanly joins all 3 threads.
class R84AffinitySession {
public:
    R84AffinitySession(unsigned logicalCpuCount,
                       bool isTr5Es = false,
                       std::unique_ptr<R84AmdMmioClock> amdMmio = std::unique_ptr<R84AmdMmioClock>(),
                       R84S07Mode mode = R84S07Mode::SafeHardwareMode);
    ~R84AffinitySession();

    R84AffinitySession(const R84AffinitySession &) = delete;
    R84AffinitySession &operator=(const R84AffinitySession &) = delete;

    // Dump Affinity ("Apply" / on_start_2_clicked).
    R84AffinityApplyResult applyDumpAffinity(const std::string &threadListText,
                                             const std::string &exemptProcessName,
                                             R84ProcessAffinityBackend *backend);

    // ALT+D/E/F async dispatch via Affinity_Thread1.
    R84AffinityApplyResult runAltHotkeyAffinity(int wparam,
                                                const std::string &processName,
                                                const std::string &altEText,
                                                const std::string &altFText,
                                                R84ProcessAffinityBackend *backend);

    // CTL+D/E/F async dispatch via Affinity_Thread2 (uses owned per-instance amdMmio).
    R84OcProfileResult runCtlOcProfile(const R84OcProfileRequest &req,
                                       R84AffinityThread2Model::HardwareContext &ctx);

    R84HotkeyThreadModel &hotkeyThread() { return hotkeyThread_; }
    bool isTr5Es() const { return isTr5Es_; }
    bool hasAmdMmio() const { return static_cast<bool>(amdMmio_); }
    unsigned logicalCpuCount() const { return logicalCpuCount_; }

    // Cleanly cancels and joins all 3 worker threads (fixes closeEvent QThread::exit without wait).
    void closeSession();

private:
    unsigned logicalCpuCount_;
    bool isTr5Es_;
    R84S07Mode mode_;
    std::unique_ptr<R84AmdMmioClock> amdMmio_; // Per-instance RAII: zero global double-free!
    R84HotkeyThreadModel hotkeyThread_;
    R84AffinityThread1Model thread1_;
    R84AffinityThread2Model thread2_;
};

// ============================================================================
// 6. mainwindow2 (All 6 Overloaded Modes, PF Monitor, Intel MSRs, Dynamic VClamp)
// ============================================================================

enum class R84MainWindow2Mode {
    PfMonitor,              // Ctor 1a (mode == 1)
    CoresScaling,           // Ctor 1b (mode != 1, static 7 benchmarks)
    LiveVfCurve,            // Ctor 2  (VF Curve / Estd VMin VF Curve)
    StaticMultiCurveBool,   // Ctor 3  (vec3d, labels, bounds, bool)
    StaticMultiCurveAmd3,   // Ctor 4  (vec3d, labels, bounds)
    StaticMultiCurveAmdInt, // Ctor 5  (vec3d, labels, bounds, int)
    DynamicVClamp           // Ctor 6  (labels, bool isAmd, 100 ms EC Bank 3)
};

enum class R84TooltipKind {
    Voltage,        // tooltip   ("Voltage: %1")
    Power,          // tooltip2  ("Power: %1")
    VrmTemp,        // tooltip3  ("VRM Temp: %1")
    AvgFreq,        // tooltip4  ("Avg Freq: %1")
    SlowestCore,    // tooltip5  ("Slowest Core: %1")
    FastestCore,    // tooltip6  ("Fastest Core: %1")
    AvgCoreTemp,    // tooltip7  ("Avg Coretemp: %1")
    HottestCoreTemp,// tooltip8  ("Hottest Coretemp: %1")
    VfVoltageFreq,  // tooltip9  ("Voltage: %1\nFreq: %2 ")
    GenericXY       // tooltip_generic ("Y: %1\nX: %2 ")
};

std::string formatMainWindow2Tooltip(R84TooltipKind kind, double x, double y);

struct R84IntelTjTempResult {
    int error;
    int avgTempC;
    int maxTempC;
    std::uint32_t msrUsed;
    std::uint32_t maskUsed;
    std::vector<unsigned> cpusQueried;
    bool legacyDivByZeroWitness;

    R84IntelTjTempResult()
        : error(0),
          avgTempC(0),
          maxTempC(0),
          msrUsed(0x19Cu),
          maskUsed(0x7Fu),
          legacyDivByZeroWitness(false) {}
};

struct R84IntelAvgMinMaxFreqResult {
    int error;
    double avgMhz;
    double minMhz;
    double maxMhz;
    double bclkUsedMhz;
    std::vector<unsigned> cpusQueried;
    bool legacyDivByZeroWitness;

    R84IntelAvgMinMaxFreqResult()
        : error(0),
          avgMhz(0.0),
          minMhz(0.0),
          maxMhz(0.0),
          bclkUsedMhz(100.0),
          legacyDivByZeroWitness(false) {}
};

struct R84IntelAvgFreqResult {
    int error;
    int avgMhz;
    double exactAvgMhz;
    double bclkProvidedMhz;
    double bclkAppliedMhz;
    std::vector<unsigned> cpusQueried;

    R84IntelAvgFreqResult()
        : error(0),
          avgMhz(0),
          exactAvgMhz(0.0),
          bclkProvidedMhz(100.0),
          bclkAppliedMhz(100.0) {}
};

// Fixes get_tj_temp (0x9175b0): real logical CPU IDs (not pow(2,2*i)), MSR 0x19C & 0x7F (not 0x1B1 & 0xFE), 0-core guard.
R84IntelTjTempResult readIntelTjTemp(R8LowLevelBus &bus,
                                     const std::vector<unsigned> &physicalCoreLogicalIds,
                                     int tjMaxC,
                                     R84S07Mode mode = R84S07Mode::SafeHardwareMode);

// Fixes get_intel_avgminmax_freq (0x91c2d0): real logical CPU IDs, 0-core guard, actual BCLK scaling.
R84IntelAvgMinMaxFreqResult readIntelAvgMinMaxFreq(
    R8LowLevelBus &bus,
    const std::vector<unsigned> &physicalCoreLogicalIds,
    double bclkMhz,
    R84S07Mode mode = R84S07Mode::SafeHardwareMode);

// Fixes get_intel_avg_freq (0x914b00): applies actual Rd_intel_bclk() instead of hardcoded 100.0 MHz.
R84IntelAvgFreqResult readIntelAvgFreq(
    R8LowLevelBus &bus,
    const std::vector<unsigned> &physicalCoreLogicalIds,
    double bclkMhz,
    bool isArlOrNvl = false,
    const std::vector<double> &granularMinusPerCore = std::vector<double>(),
    R84S07Mode mode = R84S07Mode::SafeHardwareMode);

// Cross-vendor PF Monitor live CPU telemetry (Intel MSR 0x19C/0x198 + AMD Zen 1-5 MSR 0xC0010293 & SMN 0x59800).
enum class R84PfCpuVendor {
    Intel,
    Amd,
    Unsupported
};

const char *pfCpuVendorName(R84PfCpuVendor vendor);

// Detects host CPU vendor for PF Monitor live telemetry.
// Checks CPUID leaf 0 ("GenuineIntel" / "AuthenticAMD" / other -> Unsupported),
// falling back to PCI 0:0:0 vendor (0x1022/0x1002 -> Amd, 0x8086 -> Intel),
// and defaulting to Intel when both are unimplemented/unpopulated (legacy mocks).
R84PfCpuVendor detectPfCpuVendor(R8LowLevelBus &bus,
                                 unsigned cpu = 0u,
                                 std::string *vendorOut = nullptr);

using R84OsTempFallbackFn = std::function<int(double &avgC, double &maxC)>;

struct R84AmdPfLiveResult {
    int error;
    bool isZen5;
    unsigned cpuFamily;
    double avgMhz;
    double minMhz;
    double maxMhz;
    std::vector<double> perCoreMhz;
    std::vector<unsigned> cpusQueried;
    bool tempAvailable;
    double avgTempC;
    double maxTempC;
    int tempError;
    std::uint32_t smnRawTemp;
    std::string freqSource;
    std::string tempSource;

    R84AmdPfLiveResult()
        : error(0),
          isZen5(false),
          cpuFamily(0u),
          avgMhz(0.0),
          minMhz(0.0),
          maxMhz(0.0),
          tempAvailable(false),
          avgTempC(0.0),
          maxTempC(0.0),
          tempError(0),
          smnRawTemp(0u) {}
};

// Reads live AMD Zen 1-5 per-core frequency via MSR 0xC0010293 and CPU Tctl temperature
// via NBIO SMN 0x00059800 (PCI 0:0:0 0xE0/0xE4 with optional 0xB8/0xBC retry), falling back
// to caller-supplied osTempFallback (e.g. Linux k10temp) or graceful tempAvailable=false.
// NEVER touches Intel MSRs 0x19C / 0x1B1 / 0x198.
int readAmdPfLiveTelemetry(
    R8LowLevelBus &bus,
    const std::vector<unsigned> &logicalCpus,
    R84AmdPfLiveResult &out,
    const R84OsTempFallbackFn &osTempFallback = R84OsTempFallbackFn());

struct R84PfLiveCpuTelemetryResult {
    int error;
    R84PfCpuVendor vendor;
    std::string vendorString;
    bool isZen5;
    double avgFreqMhz;
    double slowestFreqMhz;
    double fastestFreqMhz;
    bool tempAvailable;
    double avgTempC;
    double hottestTempC;
    int tempError;
    std::string freqSource;
    std::string tempSource;
    std::vector<unsigned> cpusQueried;
    std::string detail;

    R84PfLiveCpuTelemetryResult()
        : error(0),
          vendor(R84PfCpuVendor::Intel),
          isZen5(false),
          avgFreqMhz(0.0),
          slowestFreqMhz(0.0),
          fastestFreqMhz(0.0),
          tempAvailable(false),
          avgTempC(0.0),
          hottestTempC(0.0),
          tempError(0) {}
};

// Unified cross-vendor PF Monitor live telemetry entry point:
//   Intel       -> existing readIntelTjTemp + readIntelAvgMinMaxFreq
//   Amd         -> readAmdPfLiveTelemetry (ZERO reads of Intel MSR 0x19C/0x1B1/0x198)
//   Unsupported -> -ENODEV (ZERO MSR reads)
R84PfLiveCpuTelemetryResult readPfLiveCpuTelemetry(
    R8LowLevelBus &bus,
    const std::vector<unsigned> &logicalCpus,
    int intelTjMaxC,
    double intelBclkMhz,
    R84S07Mode mode = R84S07Mode::SafeHardwareMode,
    const R84OsTempFallbackFn &osTempFallback = R84OsTempFallbackFn());

// Injectable VRM/SIO telemetry sample source for mainwindow2::getpvec() (0x915e90).
// All voltages are in millivolts (mV), matching ELF "Voltage in mV" / vrm*::get_v / SIO Read_VCORE.
struct R84PfVrmInputs {
    std::uint32_t vrmCode;          // checkvrm() result (0 = unsupported, 1, 4, 5, 6, 9..11, 0x13, ...)
    bool boardUseSioVcoreFlag23b;   // [this+0x23b]: vrm6926 uses SIO_VCORE * 1.11
    bool boardUseSioVcoreFlag23c;   // [this+0x23c]: vrm132 uses SIO_VCORE
    double vrmVoltageMv;
    double vrmPowerW;
    double vrmTempC;
    double sioVcoreMv;

    R84PfVrmInputs()
        : vrmCode(0),
          boardUseSioVcoreFlag23b(false),
          boardUseSioVcoreFlag23c(false),
          vrmVoltageMv(0.0),
          vrmPowerW(0.0),
          vrmTempC(0.0),
          sioVcoreMv(0.0) {}
};

struct R84PfVrmReading {
    int error;
    double voltageMv;
    double powerW;
    double tempC;
    bool stopBrCalled;
    bool stopEcCalled;
    bool wouldExitProcess;          // Replay witness for exit(0) at 0x92335b (NEVER calls std::exit!)
    bool vrmAvailable;              // false when live CPU-only / unprobed / code-only without readings
    std::string vrmSource;          // "manual", "unavailable", "live_vrm", "probe_unavailable", "code_only_no_reading", "cli_override", "capture", "offline_input"
    std::string driverTag;
    std::string warningTitle;
    std::string warningMessage;

    R84PfVrmReading()
        : error(0),
          voltageMv(0.0),
          powerW(0.0),
          tempC(0.0),
          stopBrCalled(false),
          stopEcCalled(false),
          wouldExitProcess(false),
          vrmAvailable(true),
          vrmSource("manual") {}
};

R84PfVrmReading evaluatePfVrmReading(const R84PfVrmInputs &in,
                                     R84S07Mode mode = R84S07Mode::SafeHardwareMode);

// Constructs a non-error CPU-only PF Monitor VRM placeholder with zeroed readings
// and vrmAvailable == false (eliminating fabricated 1250 mV / 150 W / 50 C values).
R84PfVrmReading makeUnavailablePfVrmReading(const std::string &vrmSource = "unavailable");

struct R84PfLiveVrmProbeResult {
    bool available;
    int error;
    std::uint32_t vrmCode;
    R8VrmFamily family;
    R84PfVrmReading reading;

    R84PfLiveVrmProbeResult()
        : available(false),
          error(0),
          vrmCode(0u),
          family(R8VrmFamily::Unknown) {}
};

// Builds a read-only R8VrmProbeContext from CPUID / PCI host identity (mock-safe).
R8VrmProbeContext buildPfVrmProbeContext(R8LowLevelBus *bus,
                                         R84PfCpuVendor vendor,
                                         const std::string &motherboardProduct = std::string());

// Opt-in read-only live VRM probe for PF Monitor (--probe-vrm / GUI "Probe Live VRM").
// Probes EC SMBus via checkVrm() + R8VrmFactory::createByVrmCode() and reads Rail 1 / Page 0
// Vout (mV), Pout (W), and Temp (C). Gracefully falls back to available == false with
// reading.vrmAvailable == false, reading.vrmSource == "probe_unavailable", zeroed V/P/T.
R84PfLiveVrmProbeResult probePfLiveVrm(const R8VrmFactoryDeps &deps,
                                       const R8VrmProbeContext &probeCtx,
                                       R84S07Mode mode = R84S07Mode::SafeHardwareMode);

// Dynamic VClamp EC bank 3 decoder (0x926690 / 0x925f50).
struct R84DynamicVClampCurves {
    static const double kEcMvPerLsb; // 6.25 mV/LSB

    int error;
    bool isAmd;
    std::uint16_t rawPair36_37; // (ec[3,0x36] << 8) | ec[3,0x37]
    std::uint16_t rawPair38_39; // (ec[3,0x38] << 8) | ec[3,0x39]
    std::uint16_t rawPair3a_3b; // (ec[3,0x3a] << 8) | ec[3,0x3b]
    double pair36_37Mv;
    double pair38_39Mv;
    double pair3a_3bMv;
    double vMaxBaselineMv;      // AMD: pair36_37; Intel: pair38_39
    double vMinBaselineMv;      // AMD: pair38_39; Intel: pair3a_3b
    std::vector<R84Point2D> vMaxCurve;
    std::vector<R84Point2D> vMinCurve;

    R84DynamicVClampCurves()
        : error(0),
          isAmd(false),
          rawPair36_37(0),
          rawPair38_39(0),
          rawPair3a_3b(0),
          pair36_37Mv(0.0),
          pair38_39Mv(0.0),
          pair3a_3bMv(0.0),
          vMaxBaselineMv(0.0),
          vMinBaselineMv(0.0) {}
};

R84DynamicVClampCurves decodeDynamicVClampEcBank3(R8EcTransport &ec,
                                                  bool isAmd,
                                                  double coldTempC = 20.0,
                                                  double hotTempC = 80.0,
                                                  double ceilingHotVMaxMv = 0.0,
                                                  double floorColdVMinMv = 0.0);

enum class R84VClampZone {
    WithinRange,
    AboveVMax,
    BelowVMin
};

struct R84DynamicVClampSample {
    double tempC;
    double voltageMv;
    bool applied111Multiplier; // true for Intel (!isAmd) OR AMD board matching "670"
    R84VClampZone zone;

    R84DynamicVClampSample()
        : tempC(0.0),
          voltageMv(0.0),
          applied111Multiplier(false),
          zone(R84VClampZone::WithinRange) {}
};

R84DynamicVClampSample evaluateDynamicVClampSample(bool isAmd,
                                                   const std::string &boardProduct,
                                                   double amdTsi0TempC,
                                                   double intelPkgTempC,
                                                   double sioVcoreMv,
                                                   const R84DynamicVClampCurves &curves);

// Headless model of mainwindow2 (sizeof 0x240, all 6 overloaded constructors).
class R84MainWindow2Model {
public:
    static const int kPfMonitorTimerMs = 1000;
    static const int kLiveVfTimerMs = 1000;
    static const int kDynamicVClampTimerMs = 100;
    static const std::size_t kCheckboxCount = 12;
    static const std::size_t kPfMonitorWindowSamples = 205;
    static const std::size_t kCoresScalingPoints = 69;

    // Ctor 1 (mode == 1 -> PF Monitor; mode != 1 -> Cores Scaling 7-curve static).
    static R84MainWindow2Model createMode1(int ctorModeArg,
                                           std::uint32_t vrmCode,
                                           R84S07Mode mode = R84S07Mode::SafeHardwareMode);

    // Live CPU-only PF Monitor factory: allows real live CPU MSR telemetry ticks with
    // vrmAvailable == false (vrmCode == 0, driverTag == "unavailable", 0 mV / 0 W / 0 C)
    // without triggering -ENODEV, while keeping createMode1(1, 0, mode) -> -ENODEV intact.
    static R84MainWindow2Model createMode1CpuOnly(
        R84S07Mode mode = R84S07Mode::SafeHardwareMode);

    // Ctor 2 (Live VF Curve: checkboxes 9..12, 1000 ms handleTimeout2).
    static R84MainWindow2Model createLiveVfCurve(const std::vector<R84Point2D> &settingCurve,
                                                 const std::vector<R84Point2D> &voutCurve,
                                                 const std::array<double, 2> &voltageRange,
                                                 int variantFlag = 0);

    // Ctor 3 (Static Multi-Curve with bool flag).
    static R84MainWindow2Model createStaticMultiCurveBool(
        const std::vector<std::vector<R84Point2D>> &curves,
        const std::vector<std::string> &labels,
        bool extraFlag);

    // Ctor 4 (Static Multi-Curve 3-arg amdvf).
    static R84MainWindow2Model createStaticMultiCurveAmd3(
        const std::vector<std::vector<R84Point2D>> &curves,
        const std::vector<std::string> &labels);

    // Ctor 5 (Static Multi-Curve int-arg amdvf).
    static R84MainWindow2Model createStaticMultiCurveAmdInt(
        const std::vector<std::vector<R84Point2D>> &curves,
        const std::vector<std::string> &labels,
        int extraInt);

    // Ctor 6 (Dynamic VClamp: EC bank 3 0x36..0x3B @ 6.25 mV/LSB, 100 ms handlevclamp).
    static R84MainWindow2Model createDynamicVClamp(const std::vector<std::string> &labels,
                                                   bool isAmd,
                                                   R8EcTransport &ec,
                                                   double coldTempC = 20.0,
                                                   double hotTempC = 80.0);

    R84MainWindow2Mode windowMode() const { return windowMode_; }
    const std::string &windowTitle() const { return windowTitle_; }
    const std::string &chartTitle() const { return chart_.title(); }
    int timerIntervalMs() const { return timerIntervalMs_; }
    bool pollingEnabled() const { return pollingEnabled_; }
    int initError() const { return initError_; }
    bool wouldExitProcess() const { return wouldExitProcess_; }
    bool allowUnavailableVrm() const { return allowUnavailableVrm_; }
    const R84PfVrmReading &lastVrmReading() const { return lastVrmReading_; }
    const std::string &warningTitle() const { return warningTitle_; }
    const std::string &warningMessage() const { return warningMessage_; }

    // Checkboxes 0..7 = PF Monitor (checkBox..checkBox_8); 8..11 = VF Curve (checkBox_9..12).
    bool checkboxVisible(std::size_t idx) const;
    bool checkboxChecked(std::size_t idx) const;
    void setCheckboxChecked(std::size_t idx, bool checked);

    const R84ChartModel &chart() const { return chart_; }
    R84ChartModel &chart() { return chart_; }
    const R84DynamicVClampCurves &vclampCurves() const { return vclampCurves_; }
    const std::vector<std::string> &staticSeriesNames() const { return staticSeriesNames_; }

    // PF Monitor tick (handleTimeout): polls checkbox visibility & appends 8 telemetry channels.
    int tickPfMonitor(const R84PfVrmInputs &vrmIn,
                      double avgFreqMhz,
                      double slowestFreqMhz,
                      double fastestFreqMhz,
                      double avgCoreTempC,
                      double hottestCoreTempC,
                      R84S07Mode mode = R84S07Mode::SafeHardwareMode,
                      bool allowUnavailableVrm = false);

    // PF Monitor tick accepting a pre-evaluated / live-probed R84PfVrmReading directly.
    int tickPfMonitorWithReading(const R84PfVrmReading &vrm,
                                 double avgFreqMhz,
                                 double slowestFreqMhz,
                                 double fastestFreqMhz,
                                 double avgCoreTempC,
                                 double hottestCoreTempC);

    // Live VF Curve tick (handleTimeout2): updates actual Vout & VID live points.
    void tickLiveVfCurve(double actualVoutMv, double vidMv, double freqMhz);

    // Dynamic VClamp tick (handlevclamp, 100 ms): updates Current Position point.
    R84DynamicVClampSample tickDynamicVClamp(const std::string &boardProduct,
                                             double amdTsi0TempC,
                                             double intelPkgTempC,
                                             double sioVcoreMv);

    // Hover helper updating non-owning Callout with exact mainwindow2 tooltip string.
    std::string hoverPoint(R84TooltipKind kind, double x, double y, bool state);
    const R84CalloutModel &callout() const { return callout_; }

private:
    R84MainWindow2Model();
    void initStaticCurves(const std::vector<std::vector<R84Point2D>> &curves,
                          const std::vector<std::string> &labels);

    R84MainWindow2Mode windowMode_;
    std::string windowTitle_;
    int timerIntervalMs_;
    bool pollingEnabled_;
    bool isAmd_;
    int initError_;
    bool wouldExitProcess_;
    bool allowUnavailableVrm_;
    R84PfVrmReading lastVrmReading_;
    std::string warningTitle_;
    std::string warningMessage_;
    std::array<bool, kCheckboxCount> checkboxVisible_;
    std::array<bool, kCheckboxCount> checkboxChecked_;
    std::vector<std::string> staticSeriesNames_;
    R84ChartModel chart_;
    R84DynamicVClampCurves vclampCurves_;
    R84CalloutModel callout_;
    std::shared_ptr<int> seriesToken_;
};

} } // namespace octool::core
