// A QR code of `text`, dark on a white plate, on whole device pixels.
//
// White and black in every theme: a reader looks for dark on light, and the
// colours of a dark interface turned over are what some of them refuse. The
// plate fills the item, and the symbol sits in the middle of it with at least
// the four light modules round it the standard asks for.
//
// Every module is the same whole number of device pixels, so none is wider
// than its neighbour at 125% or 150% scaling. render/qr_code.h makes the
// symbol.

#pragma once

#include <optional>

#include <QQuickItem>
#include <QString>
#include <QtQmlIntegration>

#include "render/qr_code.h"

namespace revenant::ui {

class QrItem : public QQuickItem {
    Q_OBJECT
    QML_ELEMENT

    Q_PROPERTY(QString text READ text WRITE setText NOTIFY textChanged)

    // False with text to show means it is longer than a code here holds.
    Q_PROPERTY(bool drawn READ drawn NOTIFY textChanged)

public:
    explicit QrItem(QQuickItem* parent = nullptr);

    [[nodiscard]] QString text() const { return text_; }
    void setText(const QString& text);
    [[nodiscard]] bool drawn() const { return code_.has_value(); }

signals:
    void textChanged();

protected:
    QSGNode* updatePaintNode(QSGNode* old_node, UpdatePaintNodeData* data) override;
    void itemChange(ItemChange change, const ItemChangeData& value) override;

private:
    QString text_;
    std::optional<qr::Code> code_;
};

}  // namespace revenant::ui
