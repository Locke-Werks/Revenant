#include "render/qr_item.h"

#include <algorithm>
#include <cmath>
#include <vector>

#include <QByteArray>
#include <QPointF>
#include <QQuickWindow>
#include <QSGGeometry>
#include <QSGGeometryNode>
#include <QSGVertexColorMaterial>

namespace revenant::ui {
namespace {

using Vertex = QSGGeometry::ColoredPoint2D;

void add_rect(std::vector<Vertex>& out, double x0, double y0, double x1, double y1,
              unsigned char level)
{
    const auto vertex = [&](double x, double y) {
        Vertex v{};
        v.set(static_cast<float>(x), static_cast<float>(y), level, level, level, 255);
        out.push_back(v);
    };
    vertex(x0, y0);
    vertex(x1, y0);
    vertex(x0, y1);
    vertex(x1, y0);
    vertex(x1, y1);
    vertex(x0, y1);
}

class QrNode : public QSGGeometryNode {
public:
    QrNode() : geometry_(QSGGeometry::defaultAttributes_ColoredPoint2D(), 0)
    {
        geometry_.setDrawingMode(QSGGeometry::DrawTriangles);
        setGeometry(&geometry_);
        setMaterial(&material_);
    }

    QrNode(const QrNode&) = delete;
    QrNode& operator=(const QrNode&) = delete;
    QrNode(QrNode&&) = delete;
    QrNode& operator=(QrNode&&) = delete;

    void take(const std::vector<Vertex>& vertices)
    {
        geometry_.allocate(static_cast<int>(vertices.size()));
        std::copy(vertices.begin(), vertices.end(), geometry_.vertexDataAsColoredPoint2D());
        markDirty(QSGNode::DirtyGeometry);
    }

private:
    QSGGeometry geometry_;
    QSGVertexColorMaterial material_;
};

}  // namespace

QrItem::QrItem(QQuickItem* parent) : QQuickItem(parent) { setFlag(ItemHasContents, true); }

void QrItem::setText(const QString& text)
{
    if (text == text_) {
        return;
    }
    text_ = text;
    code_.reset();
    if (!text_.isEmpty()) {
        const QByteArray bytes = text_.toUtf8();
        code_ = qr::encode(std::string_view(bytes.constData(),
                                            static_cast<std::size_t>(bytes.size())));
    }
    emit textChanged();
    update();
}

void QrItem::itemChange(ItemChange change, const ItemChangeData& value)
{
    // Moved to a screen with other scaling: another number of pixels a module.
    if (change == ItemDevicePixelRatioHasChanged || change == ItemSceneChange) {
        update();
    }
    QQuickItem::itemChange(change, value);
}

QSGNode* QrItem::updatePaintNode(QSGNode* old_node, UpdatePaintNodeData* /*data*/)
{
    if (!code_.has_value() || width() <= 0.0 || height() <= 0.0 || window() == nullptr) {
        delete old_node;
        return nullptr;
    }
    auto* node = static_cast<QrNode*>(old_node);
    if (node == nullptr) {
        node = new QrNode;
    }

    const double ratio = window()->effectiveDevicePixelRatio();
    const int across = code_->size + 2 * qr::kQuietZone;
    const double side = std::min(width(), height()) * ratio;

    // Never less than one, so a code in too small an item is cut off and seen
    // to be, rather than missing.
    const double module = std::max(1.0, std::floor(side / across));

    // Where the symbol starts, in device pixels of the window, rounded there
    // because a layout is free to put the item on half of one.
    const QPointF origin = mapToScene(QPointF(0.0, 0.0)) * ratio;
    const auto start = [&](double offset, double length) {
        const double middle = (length * ratio - module * code_->size) / 2.0;
        return std::round(offset + middle) - offset;
    };
    const double left = start(origin.x(), width());
    const double top = start(origin.y(), height());

    std::vector<Vertex> vertices;
    add_rect(vertices, 0.0, 0.0, width(), height(), 255);
    for (int y = 0; y < code_->size; ++y) {
        // A run of dark modules is one rectangle.
        for (int x = 0; x < code_->size;) {
            if (!code_->dark(x, y)) {
                ++x;
                continue;
            }
            int end = x;
            while (code_->dark(end, y)) {
                ++end;
            }
            add_rect(vertices, (left + module * x) / ratio, (top + module * y) / ratio,
                     (left + module * end) / ratio, (top + module * (y + 1)) / ratio, 0);
            x = end;
        }
    }
    node->take(vertices);
    return node;
}

}  // namespace revenant::ui
