/*
 *  nextpnr -- Next Generation Place and Route
 *
 *  Copyright (C) 2018  Serge Bazanski <q3k@q3k.org>
 *
 *  Permission to use, copy, modify, and/or distribute this software for any
 *  purpose with or without fee is hereby granted, provided that the above
 *  copyright notice and this permission notice appear in all copies.
 *
 *  THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 *  WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 *  MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 *  ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 *  WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 *  ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 *  OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 *
 */

#include <cstdio>
#include <math.h>

#include <algorithm>
#include <map>
#include <set>
#include <tuple>
#include <vector>

#include <QApplication>
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QImageWriter>
#include <QMouseEvent>
#include <QWidget>

#include "QtImGui.h"
#include "imgui.h"

#include "fpgaviewwidget.h"
#include "log.h"
#include "mainwindow.h"

#if QT_VERSION_MAJOR >= 6
#define EVENT_POS(event) ((event)->position())
#else
#define EVENT_POS(event) ((event)->pos())
#endif

NEXTPNR_NAMESPACE_BEGIN

FPGAViewWidget::FPGAViewWidget(QWidget *parent)
        : QOpenGLWidget(parent), movieSaving(false), ctx_(nullptr), movieTimer_(this), lineShader_(this), zoom_(10.0f),
          rendererArgs_(new FPGAViewWidget::RendererArgs), rendererData_(new FPGAViewWidget::RendererData)
{
    colors_.background = QColor("#000000");
    colors_.grid = QColor("#333");
    colors_.frame = QColor("#808080");
    colors_.hidden = QColor("#606060");
    colors_.inactive = QColor("#303030");
    colors_.active = QColor("#f0f0f0");
    colors_.selected = QColor("#ff6600");
    colors_.hovered = QColor("#906030");
    colors_.highlight[0] = QColor("#6495ed");
    colors_.highlight[1] = QColor("#7fffd4");
    colors_.highlight[2] = QColor("#98fb98");
    colors_.highlight[3] = QColor("#ffd700");
    colors_.highlight[4] = QColor("#cd5c5c");
    colors_.highlight[5] = QColor("#fa8072");
    colors_.highlight[6] = QColor("#ff69b4");
    colors_.highlight[7] = QColor("#da70d6");

    rendererArgs_->changed = false;
    rendererArgs_->gridChanged = false;
    rendererArgs_->zoomOutbound = true;

    connect(this, SIGNAL(repaintNeeded()), this, SLOT(update()));
    connect(&movieTimer_, SIGNAL(timeout()), this, SLOT(update()));

    renderRunner_ = std::unique_ptr<PeriodicRunner>(new PeriodicRunner(this, [this] { renderLines(); }));
    renderRunner_->start();
    renderRunner_->startTimer(1000 / 2); // render lines 2 times per second
    setMouseTracking(true);

    displayBel_ = false;
    displayWire_ = false;
    displayPip_ = false;
    displayGroup_ = false;
    nativeRoutes_ = false;
    overlaysDirty_ = true;
    overviewMode_ = false;
    overviewZoom_ = 0;
}

FPGAViewWidget::~FPGAViewWidget() {}

void FPGAViewWidget::stopRenderer()
{
    renderRunner_->stop();
    ctx_ = nullptr;
}

void FPGAViewWidget::newContext(Context *ctx)
{
    renderRunner_->stop();
    ctx_ = ctx;
    renderRunner_->start();
    nativeRoutes_ = false;
    {
        std::lock_guard<std::mutex> lock_ui(ctx_->ui_mutex);
        std::lock_guard<std::mutex> lock(ctx_->mutex);
        int samples = 0;
        for (auto wire : ctx_->getWires()) {
            if (!ctx_->getDecalGraphics(ctx_->getWireDecal(wire).decal).empty()) {
                nativeRoutes_ = true;
                break;
            }
            if (++samples >= 64)
                break;
        }
        if (!nativeRoutes_) {
            samples = 0;
            for (auto pip : ctx_->getPips()) {
                if (!ctx_->getDecalGraphics(ctx_->getPipDecal(pip).decal).empty()) {
                    nativeRoutes_ = true;
                    break;
                }
                if (++samples >= 64)
                    break;
            }
        }
    }
    {
        QMutexLocker lock(&rendererArgsLock_);

        rendererArgs_->gridChanged = true;
    }
    onSelectedArchItem(std::vector<DecalXY>(), false);
    for (int i = 0; i < 8; i++)
        onHighlightGroupChanged(std::vector<DecalXY>(), i);
    {
        QMutexLocker lock(&rendererArgsLock_);
        rendererArgs_->zoomOutbound = true;
    }
    pokeRenderer();
}

QSize FPGAViewWidget::minimumSizeHint() const { return QSize(320, 200); }

QSize FPGAViewWidget::sizeHint() const { return QSize(640, 480); }

void FPGAViewWidget::initializeGL()
{
    if (!lineShader_.compile()) {
        log_error("Could not compile shader.\n");
    }
    initializeOpenGLFunctions();
    QtImGui::initialize(this);
    glClearColor(colors_.background.red() / 255, colors_.background.green() / 255, colors_.background.blue() / 255,
                 1.0);
}

float FPGAViewWidget::PickedElement::distance(Context *ctx, float wx, float wy) const
{
    // Get DecalXY for this element.
    DecalXY dec = decal(ctx);

    // Coordinates within decal.
    float dx = wx - dec.x;
    float dy = wy - dec.y;

    auto graphics = ctx->getDecalGraphics(dec.decal);
    if (graphics.size() == 0)
        return -1;

    // TODO(q3k): For multi-line decals, find intersections and also calculate distance to them.

    // Go over its' GraphicElements, and calculate the distance to them.
    std::vector<float> distances;
    std::transform(
            graphics.begin(), graphics.end(), std::back_inserter(distances), [&](const GraphicElement &ge) -> float {
                switch (ge.type) {
                case GraphicElement::TYPE_BOX: {
                    // If outside the box, return unit distance to closest border.
                    float outside_x = -1, outside_y = -1;
                    if (dx < ge.x1 || dx > ge.x2) {
                        outside_x = std::min(std::abs(dx - ge.x1), std::abs(dx - ge.x2));
                    }
                    if (dy < ge.y1 || dy > ge.y2) {
                        outside_y = std::min(std::abs(dy - ge.y1), std::abs(dy - ge.y2));
                    }
                    if (outside_x != -1 && outside_y != -1)
                        return std::min(outside_x, outside_y);

                    // If in box, return 0.
                    return 0;
                }
                case GraphicElement::TYPE_LOCAL_LINE:
                case GraphicElement::TYPE_LOCAL_ARROW:
                case GraphicElement::TYPE_LINE:
                case GraphicElement::TYPE_ARROW: {
                    // Return somewhat primitively calculated distance to segment.
                    // TODO(q3k): consider coming up with a better algorithm
                    QVector2D w;
                    if (ge.type == GraphicElement::TYPE_LOCAL_LINE || ge.type == GraphicElement::TYPE_LOCAL_ARROW) {
                        w = QVector2D(dx, dy);
                    } else {
                        w = QVector2D(wx, wy);
                    }
                    QVector2D a(ge.x1, ge.y1);
                    QVector2D b(ge.x2, ge.y2);
                    float dw = a.distanceToPoint(w) + b.distanceToPoint(w);
                    float dab = a.distanceToPoint(b);
                    return std::abs(dw - dab) / dab;
                }
                default:
                    // Not close to anything.
                    return -1;
                }
            });

    // Find smallest non -1 distance.
    // Find closest element.
    return *std::min_element(distances.begin(), distances.end(), [&](float a, float b) {
        if (a == -1)
            return false;
        if (b == -1)
            return true;
        return a < b;
    });
}

void FPGAViewWidget::renderGraphicElement(LineShaderData &out, PickQuadTree::BoundingBox &bb, const GraphicElement &el,
                                          float x, float y)
{
    if (el.type == GraphicElement::TYPE_BOX) {
        auto line = PolyLine(true);
        line.point(x + el.x1, y + el.y1);
        line.point(x + el.x2, y + el.y1);
        line.point(x + el.x2, y + el.y2);
        line.point(x + el.x1, y + el.y2);
        line.build(out);

        bb.setX0(std::min(bb.x0(), x + el.x1));
        bb.setY0(std::min(bb.y0(), y + el.y1));
        bb.setX1(std::max(bb.x1(), x + el.x2));
        bb.setY1(std::max(bb.y1(), y + el.y2));
        return;
    }

    if (el.type == GraphicElement::TYPE_LINE || el.type == GraphicElement::TYPE_ARROW ||
        el.type == GraphicElement::TYPE_LOCAL_LINE || el.type == GraphicElement::TYPE_LOCAL_ARROW) {
        PolyLine(x + el.x1, y + el.y1, x + el.x2, y + el.y2).build(out);
        bb.setX0(std::min(bb.x0(), x + el.x1));
        bb.setY0(std::min(bb.y0(), y + el.y1));
        bb.setX1(std::max(bb.x1(), x + el.x2));
        bb.setY1(std::max(bb.y1(), y + el.y2));
        return;
    }
}

void FPGAViewWidget::renderDecal(LineShaderData &out, PickQuadTree::BoundingBox &bb, const DecalXY &decal)
{
    if (decal.decal == DecalId())
        return;

    float offsetX = decal.x;
    float offsetY = decal.y;

    for (auto &el : ctx_->getDecalGraphics(decal.decal)) {
        renderGraphicElement(out, bb, el, offsetX, offsetY);
    }
}

void FPGAViewWidget::renderArchDecal(LineShaderData out[GraphicElement::STYLE_MAX], PickQuadTree::BoundingBox &bb,
                                     const DecalXY &decal)
{
    float offsetX = decal.x;
    float offsetY = decal.y;

    for (auto &el : ctx_->getDecalGraphics(decal.decal)) {
        switch (el.style) {
        case GraphicElement::STYLE_FRAME:
        case GraphicElement::STYLE_INACTIVE:
        case GraphicElement::STYLE_ACTIVE:
            renderGraphicElement(out[el.style], bb, el, offsetX, offsetY);
            break;
        default:
            break;
        }
    }
}

void FPGAViewWidget::getBelAnchor(BelId bel, float &x, float &y, float &w, float &h)
{
    auto decal = ctx_->getBelDecal(bel);
    x = decal.x;
    y = decal.y;
    w = 0;
    h = 0;
    if (decal.decal == DecalId())
        return;

    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
    auto include_point = [&](float px, float py) {
        x0 = std::min(x0, px);
        y0 = std::min(y0, py);
        x1 = std::max(x1, px);
        y1 = std::max(y1, py);
    };
    for (const auto &el : ctx_->getDecalGraphics(decal.decal)) {
        switch (el.type) {
        case GraphicElement::TYPE_BOX:
            include_point(decal.x + el.x1, decal.y + el.y1);
            include_point(decal.x + el.x2, decal.y + el.y2);
            break;
        case GraphicElement::TYPE_LABEL:
            include_point(decal.x + el.x1, decal.y + el.y1);
            break;
        case GraphicElement::TYPE_LINE:
        case GraphicElement::TYPE_ARROW:
        case GraphicElement::TYPE_LOCAL_LINE:
        case GraphicElement::TYPE_LOCAL_ARROW:
            include_point(decal.x + el.x1, decal.y + el.y1);
            include_point(decal.x + el.x2, decal.y + el.y2);
            break;
        default:
            break;
        }
    }
    if (x0 > x1 || y0 > y1)
        return;

    x = (x0 + x1) * 0.5f;
    y = (y0 + y1) * 0.5f;
    w = x1 - x0;
    h = y1 - y0;
}

void FPGAViewWidget::layoutCellPins(CellOverlay &cell)
{
    float left = cell.x - cell.w * 0.5f;
    float right = cell.x + cell.w * 0.5f;
    float top = cell.y - cell.h * 0.5f;

    std::vector<size_t> inputs, outputs, inouts;
    for (size_t i = 0; i < cell.pins.size(); ++i) {
        if (cell.pins[i].type == PORT_IN)
            inputs.push_back(i);
        else if (cell.pins[i].type == PORT_OUT)
            outputs.push_back(i);
        else
            inouts.push_back(i);
    }

    for (size_t i = 0; i < inputs.size(); ++i) {
        CellPinOverlay &pin = cell.pins[inputs[i]];
        pin.x = left;
        pin.y = top + cell.h * float(i + 1) / float(inputs.size() + 1);
    }
    for (size_t i = 0; i < outputs.size(); ++i) {
        CellPinOverlay &pin = cell.pins[outputs[i]];
        pin.x = right;
        pin.y = top + cell.h * float(i + 1) / float(outputs.size() + 1);
    }
    for (size_t i = 0; i < inouts.size(); ++i) {
        CellPinOverlay &pin = cell.pins[inouts[i]];
        pin.x = left + cell.w * float(i + 1) / float(inouts.size() + 1);
        pin.y = top;
    }
}

bool FPGAViewWidget::resolveRatsnestEnd(const RatsnestEnd &end, const QMatrix4x4 &matrix, float &x, float &y)
{
    auto project = [&](float wx, float wy, float &sx, float &sy) {
        QVector4D clip = matrix * QVector4D(wx, wy, 0.0f, 1.0f);
        if (clip.w() <= 0.0001f)
            return false;
        float ndc_x = clip.x() / clip.w();
        float ndc_y = clip.y() / clip.w();
        sx = (ndc_x * 0.5f + 0.5f) * width();
        sy = (1.0f - (ndc_y * 0.5f + 0.5f)) * height();
        return true;
    };

    if (!rendererData_->showCells || !end.have_pin || end.w <= 0 || end.h <= 0)
        return project(end.cx, end.cy, x, y);

    float ax, ay, bx, by;
    if (!project(end.cx - end.w * 0.5f, end.cy - end.h * 0.5f, ax, ay) ||
        !project(end.cx + end.w * 0.5f, end.cy + end.h * 0.5f, bx, by))
        return project(end.cx, end.cy, x, y);

    float box_w = std::abs(bx - ax);
    float box_h = std::abs(by - ay);
    if (box_w >= 5.0f && box_h >= 5.0f)
        return project(end.x, end.y, x, y);
    return project(end.cx, end.cy, x, y);
}

void FPGAViewWidget::populateQuadTree(RendererData *data, const DecalXY &decal, const PickedElement &element)
{
    float x = decal.x;
    float y = decal.y;

    for (auto &el : ctx_->getDecalGraphics(decal.decal)) {
        if (el.style == GraphicElement::STYLE_HIDDEN || el.style == GraphicElement::STYLE_FRAME) {
            continue;
        }

        bool res = true;
        if (el.type == GraphicElement::TYPE_BOX) {
            // Boxes are bounded by themselves.
            res = data->qt->insert(PickQuadTree::BoundingBox(x + el.x1, y + el.y1, x + el.x2, y + el.y2), element);
        }

        if (el.type == GraphicElement::TYPE_LINE || el.type == GraphicElement::TYPE_ARROW ||
            el.type == GraphicElement::TYPE_LOCAL_LINE || el.type == GraphicElement::TYPE_LOCAL_ARROW) {
            // Lines are bounded by their AABB slightly enlarged.
            float x0 = x + el.x1;
            float y0 = y + el.y1;
            float x1 = x + el.x2;
            float y1 = y + el.y2;
            if (x1 < x0)
                std::swap(x0, x1);
            if (y1 < y0)
                std::swap(y0, y1);

            x0 -= 0.01;
            y0 -= 0.01;
            x1 += 0.01;
            y1 += 0.01;

            res = data->qt->insert(PickQuadTree::BoundingBox(x0, y0, x1, y1), element);
        }

        if (!res) {
            NPNR_ASSERT_FALSE("populateQuadTree: could not insert element");
        }
    }
}

QMatrix4x4 FPGAViewWidget::getProjection(void)
{
    QMatrix4x4 matrix;

    const float aspect = float(width()) / float(height());
    matrix.perspective(90, aspect, zoomNear_ - 0.01f, zoomFar_ + 0.01f);
    return matrix;
}

void FPGAViewWidget::paintGL()
{
    auto gl = QOpenGLContext::currentContext()->functions();
#if defined(__APPLE__)
    const qreal retinaScale = devicePixelRatio();
#else
    const qreal retinaScale = devicePixelRatioF();
#endif
    gl->glViewport(0, 0, width() * retinaScale, height() * retinaScale);
    gl->glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    QMatrix4x4 matrix = getProjection();
    matrix.translate(0.0f, 0.0f, -zoom_);

    matrix *= viewMove_;

    // Calculate world thickness to achieve a screen 1px/1.1px line.
    float thick1Px = mouseToWorldDimensions(1, 0).x();
    float thick11Px = mouseToWorldDimensions(1.1, 0).x();
    float thick2Px = mouseToWorldDimensions(2, 0).x();

    {
        QMutexLocker locker(&rendererDataLock_);
        // Must be called from a thread holding the OpenGL context
        update_vbos();
    }

    // Render the grid.
    lineShader_.draw(GraphicElement::STYLE_GRID, colors_.grid, thick1Px, matrix);

    // Render Arch graphics.
    lineShader_.draw(GraphicElement::STYLE_FRAME, colors_.frame, thick11Px, matrix);
    lineShader_.draw(GraphicElement::STYLE_HIDDEN, colors_.hidden, thick11Px, matrix);
    lineShader_.draw(GraphicElement::STYLE_INACTIVE, colors_.inactive, thick11Px, matrix);
    lineShader_.draw(GraphicElement::STYLE_ACTIVE, colors_.active, thick11Px, matrix);

    // Draw highlighted items.
    for (int i = 0; i < 8; i++) {
        GraphicElement::style_t style = (GraphicElement::style_t)(GraphicElement::STYLE_HIGHLIGHTED0 + i);
        lineShader_.draw(style, colors_.highlight[i], thick11Px, matrix);
    }

    lineShader_.draw(GraphicElement::STYLE_SELECTED, colors_.selected, thick11Px, matrix);
    lineShader_.draw(GraphicElement::STYLE_HOVER, colors_.hovered, thick2Px, matrix);

    if (movieSaving) {
        if (movieCounter == currentFrameSkip) {
            QMutexLocker lock(&rendererArgsLock_);
            movieCounter = 0;
            QImage image = grabFramebuffer();
            if (!movieSkipSame || movieLastImage != image) {
                currentMovieFrame++;

                QString number = QString("movie_%1.png").arg(currentMovieFrame, 5, 10, QChar('0'));

                QFileInfo fileName = QFileInfo(QDir(movieDir), number);
                QImageWriter imageWriter(fileName.absoluteFilePath(), "png");
                imageWriter.write(image);
                movieLastImage = image;
            }
        } else {
            movieCounter++;
        }
    }

    // Render ImGui
    QtImGui::newFrame();
    IdString hoveredNet, selectedNet;
    {
        QMutexLocker locker(&rendererArgsLock_);
        hoveredNet = rendererArgs_->hoveredNet;
        selectedNet = rendererArgs_->selectedNet;
    }
    {
        QMutexLocker locker(&rendererDataLock_);
        drawCellOverlay(matrix, hoveredNet, selectedNet);
    }
    QMutexLocker lock(&rendererArgsLock_);
    if (!(rendererArgs_->hoveredDecal == DecalXY()) && rendererArgs_->hintText.size() > 0) {
        ImGui::SetNextWindowPos(ImVec2(rendererArgs_->x, rendererArgs_->y));
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 35.0f);
        ImGui::TextUnformatted(rendererArgs_->hintText.c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
    ImGui::Render();
}

void FPGAViewWidget::pokeRenderer(void) { renderRunner_->poke(); }

void FPGAViewWidget::enableDisableDecals(bool bels, bool wires, bool pips, bool groups)
{
    displayBel_ = bels;
    displayWire_ = wires;
    displayPip_ = pips;
    displayGroup_ = groups;
    overlaysDirty_ = true;
    pokeRenderer();
}

void FPGAViewWidget::drawCellOverlay(const QMatrix4x4 &matrix, IdString hoveredNet, IdString selectedNet)
{
    if (nativeRoutes_.load() || (rendererData_->cells.empty() && rendererData_->ratsnest.empty()))
        return;

    ImDrawList *draw_list = ImGui::GetOverlayDrawList();
    const float w = width();
    const float h = height();
    const float margin = 16.0f;

    auto project = [&](float x, float y, ImVec2 &out) {
        QVector4D clip = matrix * QVector4D(x, y, 0.0f, 1.0f);
        if (clip.w() <= 0.0001f)
            return false;
        float ndc_x = clip.x() / clip.w();
        float ndc_y = clip.y() / clip.w();
        out.x = (ndc_x * 0.5f + 0.5f) * w;
        out.y = (1.0f - (ndc_y * 0.5f + 0.5f)) * h;
        return true;
    };

    // Draw the ratsnest below the cell markers and labels. Routed nets are
    // dimmed so that the unrouted connections stand out between place and
    // route.
    const ImU32 routed_colour = IM_COL32(0, 170, 255, 28);
    const ImU32 unrouted_colour = IM_COL32(255, 150, 0, 80);
    const ImU32 hovered_colour = IM_COL32(255, 255, 255, 230);
    const ImU32 selected_colour = IM_COL32(255, 255, 0, 230);
    for (const auto &line : rendererData_->ratsnest) {
        float ax, ay, bx, by;
        if (!resolveRatsnestEnd(line.a, matrix, ax, ay) || !resolveRatsnestEnd(line.b, matrix, bx, by))
            continue;
        ImVec2 a(ax, ay), b(bx, by);
        if ((a.x < -margin && b.x < -margin) || (a.x > w + margin && b.x > w + margin) ||
            (a.y < -margin && b.y < -margin) || (a.y > h + margin && b.y > h + margin))
            continue;
        ImU32 colour = line.routed ? routed_colour : unrouted_colour;
        float thickness = 1.0f;
        if (!selectedNet.empty() && line.net == selectedNet) {
            colour = selected_colour;
            thickness = 2.5f;
        } else if (!hoveredNet.empty() && line.net == hoveredNet) {
            colour = hovered_colour;
            thickness = 2.0f;
        }
        draw_list->AddLine(a, b, colour, thickness);
    }

    // Mark the driver and sinks of the selected net.
    if (!selectedNet.empty()) {
        for (const auto &line : rendererData_->ratsnest) {
            if (line.net != selectedNet)
                continue;
            float ax, ay, bx, by;
            if (!resolveRatsnestEnd(line.a, matrix, ax, ay) || !resolveRatsnestEnd(line.b, matrix, bx, by))
                continue;
            draw_list->AddRectFilled(ImVec2(ax - 3.0f, ay - 3.0f), ImVec2(ax + 3.0f, ay + 3.0f),
                                     IM_COL32(255, 220, 0, 240));
            draw_list->AddCircleFilled(ImVec2(bx, by), 3.5f, IM_COL32(0, 220, 255, 240));
        }
    }

    // Mark every placed primitive. The bel outline and hover/click handling
    // carry the details; avoid drawing long per-cell text labels.
    const bool draw_pin_names = zoom_ < 2.0f;
    const ImU32 cell_colour = IM_COL32(255, 220, 0, 220);
    if (rendererData_->showCells) {
        for (const auto &cell : rendererData_->cells) {
            if (!cell.placed)
                continue;
            ImVec2 p;
            if (!project(cell.x, cell.y, p))
                continue;

            // Do not cull the whole cell based on its center: when zoomed in, the
            // center may be off-screen while the bel edges and pins are visible.
            // The marker, outline and individual pins are culled separately.
            if (cell.w > 0 && cell.h > 0) {
                ImVec2 box_a, box_b;
                if (project(cell.x - cell.w * 0.5f, cell.y - cell.h * 0.5f, box_a) &&
                    project(cell.x + cell.w * 0.5f, cell.y + cell.h * 0.5f, box_b)) {
                    bool box_visible = !((std::max(box_a.x, box_b.x) < -margin) ||
                                         (std::min(box_a.x, box_b.x) > w + margin) ||
                                         (std::max(box_a.y, box_b.y) < -margin) ||
                                         (std::min(box_a.y, box_b.y) > h + margin));
                    if (box_visible)
                        draw_list->AddRect(box_a, box_b, IM_COL32(255, 220, 0, 110), 0.0f, 0, 1.0f);

                    float box_w = std::max(box_a.x, box_b.x) - std::min(box_a.x, box_b.x);
                    float box_h = std::max(box_a.y, box_b.y) - std::min(box_a.y, box_b.y);

                    // Only draw pins once the bel is large enough to resolve
                    // individual stubs.
                    if (box_visible && box_w >= 5.0f && box_h >= 5.0f && !cell.pins.empty()) {
                        auto pin_colour = [](PortType type) {
                            if (type == PORT_IN)
                                return IM_COL32(0, 200, 255, 230);
                            if (type == PORT_OUT)
                                return IM_COL32(255, 170, 0, 230);
                            return IM_COL32(255, 80, 255, 230);
                        };
                        auto draw_pin = [&](float x, float y, float dx, float dy, PortType type, const std::string &name) {
                            ImU32 colour = pin_colour(type);
                            draw_list->AddLine(ImVec2(x, y), ImVec2(x + dx, y + dy), colour, 1.0f);
                            draw_list->AddCircleFilled(ImVec2(x + dx, y + dy), 1.5f, colour);
                            if (draw_pin_names) {
                                ImVec2 text_size = ImGui::CalcTextSize(name.c_str());
                                float tx = x + dx + (dx < 0 ? -text_size.x - 2.0f : 2.0f);
                                float ty = y + dy - text_size.y * 0.5f;
                                if (dx == 0)
                                    tx = x + dx - text_size.x * 0.5f;
                                draw_list->AddText(ImVec2(tx, ty), IM_COL32(220, 220, 220, 220), name.c_str());
                            }
                        };

                        for (const auto &pin : cell.pins) {
                            ImVec2 pp;
                            if (!project(pin.x, pin.y, pp))
                                continue;
                            if (pp.x < -margin || pp.x > w + margin || pp.y < -margin || pp.y > h + margin)
                                continue;
                            float dx = 0, dy = 0;
                            if (pin.type == PORT_IN)
                                dx = -4.0f;
                            else if (pin.type == PORT_OUT)
                                dx = 4.0f;
                            else
                                dy = -4.0f;
                            draw_pin(pp.x, pp.y, dx, dy, pin.type, pin.name);
                        }
                    }
                }
            }

            if (p.x >= -margin && p.x <= w + margin && p.y >= -margin && p.y <= h + margin)
                draw_list->AddCircleFilled(p, 2.0f, cell_colour);
        }
    }

    if (rendererData_->showCells && !rendererData_->cells.empty()) {
        size_t placed_cells = rendererData_->cells.size() - rendererData_->unplacedCells;
        char status[160];
        std::snprintf(status, sizeof(status), "Primitives: %zu total, %zu placed, %zu unplaced",
                      rendererData_->cells.size(), placed_cells, rendererData_->unplacedCells);
        ImVec2 status_size = ImGui::CalcTextSize(status);
        ImVec2 status_pos(8.0f, h - status_size.y - 8.0f);
        draw_list->AddRectFilled(ImVec2(status_pos.x - 3.0f, status_pos.y - 2.0f),
                                 ImVec2(status_pos.x + status_size.x + 3.0f, status_pos.y + status_size.y + 2.0f),
                                 IM_COL32(0, 0, 0, 160), 3.0f);
        draw_list->AddText(status_pos, IM_COL32(220, 220, 220, 230), status);

        // Unplaced primitives have no position in the device view, so list
        // them separately instead of silently dropping them.
        if (rendererData_->unplacedCells > 0) {
            ImGui::SetNextWindowPos(ImVec2(8.0f, 8.0f), ImGuiCond_FirstUseEver);
            ImGui::SetNextWindowBgAlpha(0.75f);
            if (ImGui::Begin("Unplaced primitives", nullptr,
                             ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing |
                                     ImGuiWindowFlags_NoNav)) {
                ImGui::Text("%zu primitive(s) without a placement:", rendererData_->unplacedCells);
                ImGui::BeginChild("UnplacedList", ImVec2(320.0f, 120.0f), true);
                for (const auto &cell : rendererData_->cells) {
                    if (cell.placed)
                        continue;
                    ImGui::Text("%s  [%s]", cell.name.c_str(), cell.type.c_str());
                }
                ImGui::EndChild();
            }
            ImGui::End();
        }
    }
}

void FPGAViewWidget::renderLines(void)
{
    if (ctx_ == nullptr)
        return;

    // Data from Context needed to render all decals.
    std::vector<std::pair<DecalXY, BelId>> belDecals;
    std::vector<std::pair<DecalXY, WireId>> wireDecals;
    std::vector<std::pair<DecalXY, PipId>> pipDecals;
    std::vector<std::pair<DecalXY, GroupId>> groupDecals;
    std::vector<CellOverlay> cellOverlays;
    std::vector<RatsnestLine> ratsnestLines;
    size_t unplacedCells = 0;
    bool decalsChanged = overlaysDirty_.exchange(false);
    bool overview = overviewMode_.load();
    bool native = nativeRoutes_.load();
    {
        // Take the UI/Normal mutex on the Context, copy over all we need as
        // fast as we can.
        std::lock_guard<std::mutex> lock_ui(ctx_->ui_mutex);
        std::lock_guard<std::mutex> lock(ctx_->mutex);

        // For now, collapse any decal changes into change of all decals.
        // TODO(q3k): fix this
        if (ctx_->allUiReload) {
            ctx_->allUiReload = false;
            decalsChanged = true;
        }
        if (ctx_->frameUiReload) {
            ctx_->frameUiReload = false;
            decalsChanged = true;
        }
        if (ctx_->belUiReload.size() > 0) {
            ctx_->belUiReload.clear();
            decalsChanged = true;
        }
        if (ctx_->wireUiReload.size() > 0) {
            ctx_->wireUiReload.clear();
            decalsChanged = true;
        }
        if (ctx_->pipUiReload.size() > 0) {
            ctx_->pipUiReload.clear();
            decalsChanged = true;
        }
        if (ctx_->groupUiReload.size() > 0) {
            ctx_->groupUiReload.clear();
            decalsChanged = true;
        }

        // Local copy of decals, taken as fast as possible to not block the P&R.
        if (decalsChanged) {
            if (displayBel_) {
                for (auto bel : ctx_->getBels()) {
                    belDecals.push_back({ctx_->getBelDecal(bel), bel});
                }
            }
            if (displayWire_ && !overview) {
                for (auto wire : ctx_->getWires()) {
                    wireDecals.push_back({ctx_->getWireDecal(wire), wire});
                }
            }
            if (displayPip_ && !overview) {
                for (auto pip : ctx_->getPips()) {
                    pipDecals.push_back({ctx_->getPipDecal(pip), pip});
                }
            }
            if (displayGroup_) {
                for (auto group : ctx_->getGroups()) {
                    groupDecals.push_back({ctx_->getGroupDecal(group), group});
                }
            }
            if (!native && (displayBel_ || displayWire_)) {
                for (auto &pair : ctx_->cells) {
                    if (QThread::currentThread()->isInterruptionRequested())
                        return;
                    CellInfo *cell = pair.second.get();
                    CellOverlay overlay;
                    overlay.id = cell->name;
                    overlay.name = ctx_->nameOf(cell);
                    overlay.type = cell->type.c_str(ctx_);
                    overlay.placed = cell->bel != BelId();
                    if (overlay.placed) {
                        getBelAnchor(cell->bel, overlay.x, overlay.y, overlay.w, overlay.h);
                        for (auto pin : ctx_->getBelPins(cell->bel)) {
                            CellPinOverlay pin_overlay;
                            pin_overlay.id = pin;
                            pin_overlay.name = pin.c_str(ctx_);
                            pin_overlay.type = ctx_->getBelPinType(cell->bel, pin);
                            overlay.pins.push_back(std::move(pin_overlay));
                        }
                        layoutCellPins(overlay);
                    } else {
                        ++unplacedCells;
                    }
                    cellOverlays.push_back(std::move(overlay));
                }
                std::sort(cellOverlays.begin(), cellOverlays.end(), [](const CellOverlay &a, const CellOverlay &b) {
                    if (a.placed != b.placed)
                        return a.placed > b.placed;
                    return a.name < b.name;
                });
            }
            if (!native && displayWire_) {
                std::map<IdString, const CellOverlay *> cells_by_id;
                for (const auto &cell : cellOverlays)
                    cells_by_id[cell.id] = &cell;

                auto getPinEnd = [&](CellInfo *cell, IdString port, RatsnestEnd &end) {
                    if (cell == nullptr || cell->bel == BelId())
                        return false;
                    auto cell_it = cells_by_id.find(cell->name);
                    if (cell_it == cells_by_id.end())
                        return false;
                    const CellOverlay &overlay = *cell_it->second;
                    end.cx = overlay.x;
                    end.cy = overlay.y;
                    end.w = overlay.w;
                    end.h = overlay.h;
                    end.x = overlay.x;
                    end.y = overlay.y;
                    end.have_pin = false;
                    if (!overlay.placed)
                        return false;

                    for (auto bel_pin : ctx_->getBelPinsForCellPin(cell, port)) {
                        for (const auto &pin : overlay.pins) {
                            if (pin.id == bel_pin) {
                                end.x = pin.x;
                                end.y = pin.y;
                                end.have_pin = true;
                                return true;
                            }
                        }
                    }
                    // Fall back to the cell center if the port has no
                    // resolvable bel pin.
                    return true;
                };

                // One ratsnest edge per connected cell pair and net; do not
                // draw one line per port bit.
                std::set<std::tuple<IdString, IdString, IdString>> seen;
                for (auto &pair : ctx_->nets) {
                    if (QThread::currentThread()->isInterruptionRequested())
                        return;
                    NetInfo *net = pair.second.get();
                    if (net->driver.cell == nullptr)
                        continue;
                    RatsnestEnd a, b;
                    if (!getPinEnd(net->driver.cell, net->driver.port, a))
                        continue;
                    for (auto &user : net->users) {
                        if (user.cell == nullptr || user.cell == net->driver.cell)
                            continue;
                        if (!getPinEnd(user.cell, user.port, b))
                            continue;
                        if (a.x == b.x && a.y == b.y && a.cx == b.cx && a.cy == b.cy)
                            continue;
                        IdString cell_a = net->driver.cell->name;
                        IdString cell_b = user.cell->name;
                        if (cell_b < cell_a)
                            std::swap(cell_a, cell_b);
                        if (!seen.emplace(net->name, cell_a, cell_b).second)
                            continue;
                        RatsnestLine line;
                        line.net = net->name;
                        line.a = a;
                        line.b = b;
                        line.routed = !net->wires.empty();
                        ratsnestLines.push_back(std::move(line));
                    }
                }
            }
        }
    }

    // Arguments from the main UI thread on what we should render.
    std::vector<DecalXY> selectedDecals;
    DecalXY hoveredDecal;
    std::vector<DecalXY> highlightedDecals[8];
    bool highlightedOrSelectedChanged;
    bool gridChanged;
    {
        // Take the renderer arguments lock, copy over all we need.
        QMutexLocker lock(&rendererArgsLock_);

        selectedDecals = rendererArgs_->selectedDecals;
        hoveredDecal = rendererArgs_->hoveredDecal;

        for (int i = 0; i < 8; i++)
            highlightedDecals[i] = rendererArgs_->highlightedDecals[i];

        highlightedOrSelectedChanged = rendererArgs_->changed;
        gridChanged = rendererArgs_->gridChanged;
        rendererArgs_->changed = false;
        rendererArgs_->gridChanged = false;
    }

    // Render decals if necessary.
    if (decalsChanged) {
        int last_render[GraphicElement::STYLE_HIGHLIGHTED0];
        {
            QMutexLocker locker(&rendererDataLock_);
            for (int i = 0; i < GraphicElement::STYLE_HIGHLIGHTED0; i++)
                last_render[i] = rendererData_->gfxByStyle[(enum GraphicElement::style_t)i].last_render;
        }

        auto data = std::unique_ptr<FPGAViewWidget::RendererData>(new FPGAViewWidget::RendererData);
        // Reset bounding box.
        data->bbGlobal.clear();

        // Draw Bels.
        if (displayBel_) {
            for (auto const &decal : belDecals) {
                if (QThread::currentThread()->isInterruptionRequested())
                    return;
                renderArchDecal(data->gfxByStyle, data->bbGlobal, decal.first);
            }
        }
        // Draw Wires.
        if (displayWire_) {
            for (auto const &decal : wireDecals) {
                if (QThread::currentThread()->isInterruptionRequested())
                    return;
                renderArchDecal(data->gfxByStyle, data->bbGlobal, decal.first);
            }
        }
        // Draw Pips.
        if (displayPip_) {
            for (auto const &decal : pipDecals) {
                if (QThread::currentThread()->isInterruptionRequested())
                    return;
                renderArchDecal(data->gfxByStyle, data->bbGlobal, decal.first);
            }
        }
        // Draw Groups.
        if (displayGroup_) {
            for (auto const &decal : groupDecals) {
                if (QThread::currentThread()->isInterruptionRequested())
                    return;
                renderArchDecal(data->gfxByStyle, data->bbGlobal, decal.first);
            }
        }

        data->cells = std::move(cellOverlays);
        data->ratsnest = std::move(ratsnestLines);
        data->unplacedCells = unplacedCells;
        data->showCells = displayBel_ && !native;

        // Bounding box should be calculated by now.
        NPNR_ASSERT(data->bbGlobal.w() != 0);
        NPNR_ASSERT(data->bbGlobal.h() != 0);

        // Enlarge the bounding box slightly for the picking - when we insert
        // elements into it, we enlarge their bounding boxes slightly, so
        // we need to give ourselves some sagery margin here.
        auto bb = data->bbGlobal;
        bb.setX0(bb.x0() - 1);
        bb.setY0(bb.y0() - 1);
        bb.setX1(bb.x1() + 1);
        bb.setY1(bb.y1() + 1);

        // Populate picking quadtree.
        data->qt = std::unique_ptr<PickQuadTree>(new PickQuadTree(bb));
        for (auto const &decal : belDecals) {
            populateQuadTree(data.get(), decal.first,
                             PickedElement::fromBel(decal.second, decal.first.x, decal.first.y));
        }
        for (auto const &decal : wireDecals) {
            populateQuadTree(data.get(), decal.first,
                             PickedElement::fromWire(decal.second, decal.first.x, decal.first.y));
        }
        for (auto const &decal : pipDecals) {
            populateQuadTree(data.get(), decal.first,
                             PickedElement::fromPip(decal.second, decal.first.x, decal.first.y));
        }
        for (auto const &decal : groupDecals) {
            populateQuadTree(data.get(), decal.first,
                             PickedElement::fromGroup(decal.second, decal.first.x, decal.first.y));
        }

        // Swap over.
        {
            QMutexLocker lock(&rendererDataLock_);

            // If we're not re-rendering any highlights/selections, let's
            // copy them over from the current object.
            data->gfxGrid = rendererData_->gfxGrid;
            if (!highlightedOrSelectedChanged) {
                data->gfxSelected = rendererData_->gfxSelected;
                data->gfxHovered = rendererData_->gfxHovered;
                for (int i = 0; i < 8; i++)
                    data->gfxHighlighted[i] = rendererData_->gfxHighlighted[i];
            }
            for (int i = 0; i < GraphicElement::STYLE_HIGHLIGHTED0; i++)
                data->gfxByStyle[(enum GraphicElement::style_t)i].last_render = ++last_render[i];
            rendererData_ = std::move(data);
        }
    }
    if (gridChanged) {
        QMutexLocker locker(&rendererDataLock_);
        rendererData_->gfxGrid.clear();
        // Render grid.
        for (float i = 0.0f; i < 1.0f * ctx_->getGridDimX() + 1; i += 1.0f) {
            PolyLine(i, 0.0f, i, 1.0f * ctx_->getGridDimY()).build(rendererData_->gfxGrid);
        }
        for (float i = 0.0f; i < 1.0f * ctx_->getGridDimY() + 1; i += 1.0f) {
            PolyLine(0.0f, i, 1.0f * ctx_->getGridDimX(), i).build(rendererData_->gfxGrid);
        }
        rendererData_->bbGlobal.setX0(-1.0f);
        rendererData_->bbGlobal.setY0(-1.0f);
        rendererData_->bbGlobal.setX1(1.0f * (ctx_->getGridDimX() + 1));
        rendererData_->bbGlobal.setY1(1.0f * (ctx_->getGridDimY() + 1));
        rendererData_->gfxGrid.last_render++;
    }
    if (highlightedOrSelectedChanged) {
        QMutexLocker locker(&rendererDataLock_);

        // Whether the currently being hovered decal is also selected.
        bool hoveringSelected = false;
        // Render selected.
        rendererData_->bbSelected.clear();
        rendererData_->gfxSelected.clear();
        for (auto &decal : selectedDecals) {
            if (decal == hoveredDecal)
                hoveringSelected = true;
            renderDecal(rendererData_->gfxSelected, rendererData_->bbSelected, decal);
        }
        rendererData_->gfxSelected.last_render++;

        // Render hovered.
        rendererData_->gfxHovered.clear();
        if (!hoveringSelected) {
            renderDecal(rendererData_->gfxHovered, rendererData_->bbGlobal, hoveredDecal);
        }
        rendererData_->gfxHovered.last_render++;

        // Render highlighted.
        for (int i = 0; i < 8; i++) {
            rendererData_->gfxHighlighted[i].clear();
            for (auto &decal : highlightedDecals[i]) {
                renderDecal(rendererData_->gfxHighlighted[i], rendererData_->bbGlobal, decal);
            }
            rendererData_->gfxHighlighted[i].last_render++;
        }
    }

    {
        QMutexLocker lock(&rendererArgsLock_);

        if (rendererArgs_->zoomOutbound) {
            zoomOutbound();
            rendererArgs_->zoomOutbound = false;
        }
    }
    if (decalsChanged || gridChanged || highlightedOrSelectedChanged)
        Q_EMIT repaintNeeded();
}

void FPGAViewWidget::movieStart(QString dir, long frameSkip, bool skipSame)
{
    QMutexLocker locker(&rendererArgsLock_);
    movieLastImage = QImage();
    movieSkipSame = skipSame;
    movieDir = dir;
    currentMovieFrame = 0;
    movieCounter = 0;
    currentFrameSkip = frameSkip;
    movieSaving = true;
    movieTimer_.start(1000 / 20); // 20 fps
}

void FPGAViewWidget::movieStop()
{
    QMutexLocker locker(&rendererArgsLock_);
    movieSaving = false;
    movieTimer_.stop();
}

void FPGAViewWidget::onSelectedArchItem(std::vector<DecalXY> decals, bool keep)
{
    {
        QMutexLocker locker(&rendererArgsLock_);
        if (keep) {
            std::copy(decals.begin(), decals.end(), std::back_inserter(rendererArgs_->selectedDecals));
        } else {
            rendererArgs_->selectedDecals = decals;
        }
        rendererArgs_->changed = true;
    }
    pokeRenderer();
}

void FPGAViewWidget::onSelectedNet(IdString net)
{
    {
        QMutexLocker locker(&rendererArgsLock_);
        rendererArgs_->selectedNet = net;
        rendererArgs_->changed = true;
    }
    pokeRenderer();
    update();
}

void FPGAViewWidget::zoomToBel(BelId bel)
{
    if (bel == BelId())
        return;

    PickQuadTree::BoundingBox bb;
    bb.clear();
    {
        std::lock_guard<std::mutex> lock_ui(ctx_->ui_mutex);
        std::lock_guard<std::mutex> lock(ctx_->mutex);
        float x, y, w, h;
        getBelAnchor(bel, x, y, w, h);
        bb.setX0(x - w * 0.5f);
        bb.setY0(y - h * 0.5f);
        bb.setX1(x + w * 0.5f);
        bb.setY1(y + h * 0.5f);
    }
    if (bb.w() < 0.5f) {
        bb.setX0(bb.x0() - 0.5f);
        bb.setX1(bb.x1() + 0.5f);
    }
    if (bb.h() < 0.5f) {
        bb.setY0(bb.y0() - 0.5f);
        bb.setY1(bb.y1() + 0.5f);
    }
    zoomToBB(bb, 1.0f, true);
    update();
}

void FPGAViewWidget::zoomToCell(IdString cell)
{
    BelId bel;
    {
        std::lock_guard<std::mutex> lock_ui(ctx_->ui_mutex);
        std::lock_guard<std::mutex> lock(ctx_->mutex);
        auto it = ctx_->cells.find(cell);
        if (it != ctx_->cells.end())
            bel = it->second->bel;
    }
    if (bel != BelId())
        zoomToBel(bel);
}

void FPGAViewWidget::zoomToNet(IdString net_id)
{
    PickQuadTree::BoundingBox bb;
    bb.clear();
    {
        std::lock_guard<std::mutex> lock_ui(ctx_->ui_mutex);
        std::lock_guard<std::mutex> lock(ctx_->mutex);
        auto net_it = ctx_->nets.find(net_id);
        if (net_it == ctx_->nets.end())
            return;
        NetInfo *net = net_it->second.get();
        auto add_cell = [&](CellInfo *cell) {
            if (cell == nullptr || cell->bel == BelId())
                return;
            float x, y, w, h;
            getBelAnchor(cell->bel, x, y, w, h);
            bb.setX0(std::min(bb.x0(), x - w * 0.5f));
            bb.setY0(std::min(bb.y0(), y - h * 0.5f));
            bb.setX1(std::max(bb.x1(), x + w * 0.5f));
            bb.setY1(std::max(bb.y1(), y + h * 0.5f));
        };
        add_cell(net->driver.cell);
        for (const auto &user : net->users)
            add_cell(user.cell);
    }
    if (bb.x0() > bb.x1() || bb.y0() > bb.y1())
        return;
    if (bb.w() < 0.5f) {
        bb.setX0(bb.x0() - 0.5f);
        bb.setX1(bb.x1() + 0.5f);
    }
    if (bb.h() < 0.5f) {
        bb.setY0(bb.y0() - 0.5f);
        bb.setY1(bb.y1() + 0.5f);
    }
    zoomToBB(bb, 1.0f, true);
    update();
}

void FPGAViewWidget::onHighlightGroupChanged(std::vector<DecalXY> decals, int group)
{
    {
        QMutexLocker locker(&rendererArgsLock_);
        rendererArgs_->highlightedDecals[group] = decals;
        rendererArgs_->changed = true;
    }
    pokeRenderer();
}

void FPGAViewWidget::onHoverItemChanged(DecalXY decal)
{
    QMutexLocker locked(&rendererArgsLock_);
    rendererArgs_->hoveredDecal = decal;
    rendererArgs_->changed = true;
    pokeRenderer();
}

void FPGAViewWidget::resizeGL(int width, int height) {}

FPGAViewWidget::OverlayPick FPGAViewWidget::pickOverlay(int x, int y)
{
    OverlayPick best;
    best.distance2 = 1e30f;

    QMatrix4x4 matrix = getProjection();
    matrix.translate(0.0f, 0.0f, -zoom_);
    matrix *= viewMove_;

    const float pick_radius = 8.0f;
    const float pick_radius2 = pick_radius * pick_radius;
    QMutexLocker locker(&rendererDataLock_);
    for (const auto &line : rendererData_->ratsnest) {
        float ax, ay, bx, by;
        if (!resolveRatsnestEnd(line.a, matrix, ax, ay) || !resolveRatsnestEnd(line.b, matrix, bx, by))
            continue;
        ImVec2 a(ax, ay), b(bx, by);

        float dx = b.x - a.x;
        float dy = b.y - a.y;
        float len2 = dx * dx + dy * dy;
        float t = 0.0f;
        if (len2 > 0.0001f)
            t = ((x - a.x) * dx + (y - a.y) * dy) / len2;
        t = std::max(0.0f, std::min(1.0f, t));
        float qx = a.x + t * dx;
        float qy = a.y + t * dy;
        float d2 = (x - qx) * (x - qx) + (y - qy) * (y - qy);
        if (d2 <= pick_radius2 && d2 < best.distance2) {
            best.type = ElementType::NET;
            best.net = line.net;
            best.distance2 = d2;
        }
    }
    return best;
}

boost::optional<FPGAViewWidget::PickedElement> FPGAViewWidget::pickElement(float worldx, float worldy)
{
    // Get elements from renderer whose BBs correspond to the pick.
    std::vector<PickedElement> elems;
    {
        QMutexLocker locker(&rendererDataLock_);
        if (rendererData_->qt == nullptr) {
            return {};
        }
        elems = rendererData_->qt->get(worldx, worldy);
    }

    if (elems.size() == 0) {
        return {};
    }

    // Calculate distances to all elements picked.
    using ElemDist = std::pair<const PickedElement *, float>;
    std::vector<ElemDist> distances;
    std::transform(elems.begin(), elems.end(), std::back_inserter(distances), [&](const PickedElement &e) -> ElemDist {
        return std::make_pair(&e, e.distance(ctx_, worldx, worldy));
    });

    // Find closest non -1 element.
    auto closest = std::min_element(distances.begin(), distances.end(), [&](const ElemDist &a, const ElemDist &b) {
        if (a.second == -1)
            return false;
        if (b.second == -1)
            return true;
        return a.second < b.second;
    });

    // All out of reach?
    if (closest->second < 0) {
        return {};
    }

    return *(closest->first);
}

void FPGAViewWidget::mousePressEvent(QMouseEvent *event)
{
    ImGuiIO &io = ImGui::GetIO();
    if (io.WantCaptureMouse)
        return;

    bool shift = QApplication::keyboardModifiers().testFlag(Qt::ShiftModifier);
    bool ctrl = QApplication::keyboardModifiers().testFlag(Qt::ControlModifier);
    bool btn_right = event->buttons() & Qt::RightButton;
    bool btn_mid = event->buttons() & Qt::MiddleButton;
    bool btn_left = event->buttons() & Qt::LeftButton;

    if (btn_right || btn_mid || (btn_left && shift)) {
        lastDragPos_ = event->pos();
    }
    if (btn_left && !shift) {
        const int mx = EVENT_POS(event).x();
        const int my = EVENT_POS(event).y();
        auto overlay = pickOverlay(mx, my);
        if (overlay.type == ElementType::NET) {
            {
                QMutexLocker locked(&rendererArgsLock_);
                if (!ctrl)
                    rendererArgs_->selectedDecals.clear();
                rendererArgs_->selectedNet = overlay.net;
                rendererArgs_->changed = true;
            }
            clickedNet(overlay.net, ctrl);
            pokeRenderer();
            return;
        }

        auto world = mouseToWorldCoordinates(mx, my);
        auto closestOr = pickElement(world.x(), world.y());
        if (!closestOr) {
            // If we clicked on empty space and aren't holding down ctrl,
            // clear the selection.
            if (!ctrl) {
                QMutexLocker locked(&rendererArgsLock_);
                rendererArgs_->selectedDecals.clear();
                rendererArgs_->selectedNet = IdString();
                rendererArgs_->changed = true;
                pokeRenderer();
            }
            return;
        }

        auto closest = closestOr.get();
        if (!ctrl) {
            QMutexLocker locked(&rendererArgsLock_);
            rendererArgs_->selectedNet = IdString();
        }
        if (closest.type == ElementType::BEL) {
            clickedBel(closest.bel, ctrl);
        } else if (closest.type == ElementType::WIRE) {
            clickedWire(closest.wire, ctrl);
        } else if (closest.type == ElementType::PIP) {
            clickedPip(closest.pip, ctrl);
        }
    }
}

void FPGAViewWidget::mouseMoveEvent(QMouseEvent *event)
{
    ImGuiIO &io = ImGui::GetIO();
    if (io.WantCaptureMouse)
        return;

    bool shift = QApplication::keyboardModifiers().testFlag(Qt::ShiftModifier);
    bool btn_right = event->buttons() & Qt::RightButton;
    bool btn_mid = event->buttons() & Qt::MiddleButton;
    bool btn_left = event->buttons() & Qt::LeftButton;

    if (btn_right || btn_mid || (btn_left && shift)) {
        const int dx = EVENT_POS(event).x() - lastDragPos_.x();
        const int dy = EVENT_POS(event).y() - lastDragPos_.y();
        lastDragPos_ = event->pos();

        auto world = mouseToWorldDimensions(dx, dy);
        viewMove_.translate(world.x(), -world.y());

        update();
        return;
    }

    const int mx = EVENT_POS(event).x();
    const int my = EVENT_POS(event).y();
    auto overlay = pickOverlay(mx, my);
    if (overlay.type == ElementType::NET) {
        auto net_it = ctx_->nets.find(overlay.net);
        if (net_it == ctx_->nets.end())
            return;
        NetInfo *net = net_it->second.get();
        {
            QMutexLocker locked(&rendererArgsLock_);
            rendererArgs_->hoveredDecal = DecalXY();
            rendererArgs_->hoveredNet = overlay.net;
            rendererArgs_->changed = true;
            rendererArgs_->x = mx;
            rendererArgs_->y = my;
            rendererArgs_->hintText = std::string("NET\n") + ctx_->nameOf(net);
            if (net->driver.cell != nullptr) {
                rendererArgs_->hintText += std::string("\nDRIVER\n") + net->driver.cell->name.c_str(ctx_) + "." +
                                           net->driver.port.c_str(ctx_);
            }
            rendererArgs_->hintText += std::string("\nSINKS\n") + std::to_string(net->users.entries());
            rendererArgs_->hintText += net->wires.empty() ? "\nSTATUS\nunrouted" : "\nSTATUS\nrouted";
            pokeRenderer();
        }
        update();
        return;
    }

    auto world = mouseToWorldCoordinates(mx, my);
    auto closestOr = pickElement(world.x(), world.y());
    // No elements? No decal.
    if (!closestOr) {
        QMutexLocker locked(&rendererArgsLock_);
        rendererArgs_->hoveredDecal = DecalXY();
        rendererArgs_->hoveredNet = IdString();
        rendererArgs_->changed = true;
        rendererArgs_->hintText = "";
        pokeRenderer();
        return;
    }

    auto closest = closestOr.get();

    {
        QMutexLocker locked(&rendererArgsLock_);
        rendererArgs_->hoveredDecal = closest.decal(ctx_);
        rendererArgs_->hoveredNet = IdString();
        rendererArgs_->changed = true;
        rendererArgs_->x = mx;
        rendererArgs_->y = my;
        if (closest.type == ElementType::BEL) {
            rendererArgs_->hintText = std::string("BEL\n") + ctx_->getBelName(closest.bel).str(ctx_);
            CellInfo *cell = ctx_->getBoundBelCell(closest.bel);
            if (cell != nullptr) {
                rendererArgs_->hintText += std::string("\nCELL\n") + ctx_->nameOf(cell);
                rendererArgs_->hintText += std::string("\nTYPE\n") + cell->type.c_str(ctx_);
                rendererArgs_->hintText += std::string("\nSTATUS\nplaced");
                rendererArgs_->hintText += std::string("\nPORTS\n") + std::to_string(cell->ports.size());
            }
        } else if (closest.type == ElementType::WIRE) {
            rendererArgs_->hintText = std::string("WIRE\n") + ctx_->getWireName(closest.wire).str(ctx_);
            NetInfo *net = ctx_->getBoundWireNet(closest.wire);
            if (net != nullptr)
                rendererArgs_->hintText += std::string("\nNET\n") + ctx_->nameOf(net);
        } else if (closest.type == ElementType::PIP) {
            rendererArgs_->hintText = std::string("PIP\n") + ctx_->getPipName(closest.pip).str(ctx_);
            NetInfo *net = ctx_->getBoundPipNet(closest.pip);
            if (net != nullptr)
                rendererArgs_->hintText += std::string("\nNET\n") + ctx_->nameOf(net);
        } else if (closest.type == ElementType::GROUP) {
            rendererArgs_->hintText = std::string("GROUP\n") + ctx_->getGroupName(closest.group).str(ctx_);
        } else
            rendererArgs_->hintText = "";

        pokeRenderer();
    }
    update();
}

// Invert the projection matrix to calculate screen/mouse to world/grid
// coordinates.
QVector4D FPGAViewWidget::mouseToWorldCoordinates(int x, int y)
{
    auto projection = getProjection();

    QMatrix4x4 vp;
    vp.viewport(0, 0, width(), height());

    QVector4D vec(x, y, 1, 1);
    vec = vp.inverted() * vec;
    vec = projection.inverted() * QVector4D(vec.x(), vec.y(), -1, 1);

    // Hic sunt dracones.
    // TODO(q3k): grab a book, remind yourself linear algebra and undo this
    // operation properly.
    QVector3D ray = vec.toVector3DAffine();
    ray.normalize();
    ray.setX((ray.x() / -ray.z()) * zoom_);
    ray.setY((ray.y() / ray.z()) * zoom_);
    ray.setZ(1.0);

    vec = viewMove_.inverted() * QVector4D(ray.x(), ray.y(), ray.z(), 1.0);
    vec.setZ(0);

    return vec;
}

QVector4D FPGAViewWidget::mouseToWorldDimensions(float x, float y)
{
    QMatrix4x4 p = getProjection();
    p.translate(0.0f, 0.0f, -zoom_);
    QVector2D unit = p.map(QVector4D(1, 1, 0, 1)).toVector2DAffine();

    float sx = (((float)x) / (width() / 2));
    float sy = (((float)y) / (height() / 2));
    return QVector4D(sx / unit.x(), sy / unit.y(), 0, 1);
}

void FPGAViewWidget::wheelEvent(QWheelEvent *event)
{
    ImGuiIO &io = ImGui::GetIO();
    if (io.WantCaptureMouse)
        return;

    QPoint degree = event->angleDelta() / 8;

    if (!degree.isNull())
        zoom(degree.y());
}

void FPGAViewWidget::updateOverviewMode()
{
    bool overview = overviewZoom_ > 0 && zoom_ > overviewZoom_ * 0.75f;
    if (overview != overviewMode_) {
        overviewMode_ = overview;
        overlaysDirty_ = true;
        pokeRenderer();
    }
}

void FPGAViewWidget::zoom(int level)
{
    if (zoom_ < zoomLvl1_) {
        zoom_ -= level / 500.0;
    } else if (zoom_ < zoomLvl2_) {
        zoom_ -= level / 100.0;
    } else {
        zoom_ -= level / 10.0;
    }

    if (zoom_ < zoomNear_)
        zoom_ = zoomNear_;
    else if (zoom_ > zoomFar_)
        zoom_ = zoomFar_;
    updateOverviewMode();
    update();
}

void FPGAViewWidget::clampZoom()
{
    if (zoom_ < zoomNear_)
        zoom_ = zoomNear_;
    else if (zoom_ > zoomFar_)
        zoom_ = zoomFar_;
}

void FPGAViewWidget::zoomIn() { zoom(10); }

void FPGAViewWidget::zoomOut() { zoom(-10); }

void FPGAViewWidget::zoomToBB(const PickQuadTree::BoundingBox &bb, float margin, bool clamp)
{
    if (fabs(bb.w()) < 0.00005 && fabs(bb.h()) < 0.00005)
        return;

    viewMove_.setToIdentity();
    viewMove_.translate(-(bb.x0() + bb.w() / 2), -(bb.y0() + bb.h() / 2));

    // Our FOV is π/2, so distance for camera to see a plane of width H is H/2.
    // We add 1 unit to cover half a unit of extra space around.
    float distance_w = bb.w() / 2 + margin;
    float distance_h = bb.h() / 2 + margin;
    zoom_ = std::max(distance_w, distance_h);
    if (clamp)
        clampZoom();
    updateOverviewMode();
}

void FPGAViewWidget::zoomSelected()
{
    {
        QMutexLocker lock(&rendererDataLock_);
        if (rendererData_->bbSelected.x0() != std::numeric_limits<float>::infinity())
            zoomToBB(rendererData_->bbSelected, 0.5f, true);
    }
    update();
}

void FPGAViewWidget::zoomOutbound()
{
    {
        QMutexLocker lock(&rendererDataLock_);
        zoomToBB(rendererData_->bbGlobal, 1.0f, false);
        zoomFar_ = zoom_;
        overviewZoom_ = zoom_;
    }
    updateOverviewMode();
    Q_EMIT repaintNeeded();
}

void FPGAViewWidget::leaveEvent(QEvent *event)
{
    QMutexLocker locked(&rendererArgsLock_);
    rendererArgs_->hoveredDecal = DecalXY();
    rendererArgs_->hoveredNet = IdString();
    rendererArgs_->changed = true;
    rendererArgs_->hintText = "";
    pokeRenderer();
}

void FPGAViewWidget::update_vbos()
{
    lineShader_.update_vbos(GraphicElement::STYLE_GRID, rendererData_->gfxGrid);

    for (int style = GraphicElement::STYLE_FRAME; style < GraphicElement::STYLE_HIGHLIGHTED0; style++) {
        lineShader_.update_vbos((enum GraphicElement::style_t)(style), rendererData_->gfxByStyle[style]);
    }

    for (int i = 0; i < 8; i++) {
        GraphicElement::style_t style = (GraphicElement::style_t)(GraphicElement::STYLE_HIGHLIGHTED0 + i);
        lineShader_.update_vbos(style, rendererData_->gfxHighlighted[i]);
    }

    lineShader_.update_vbos(GraphicElement::STYLE_SELECTED, rendererData_->gfxSelected);
    lineShader_.update_vbos(GraphicElement::STYLE_HOVER, rendererData_->gfxHovered);
}

NEXTPNR_NAMESPACE_END
