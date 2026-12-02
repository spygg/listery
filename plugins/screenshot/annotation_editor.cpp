#include "annotation_editor.h"

#include <QApplication>
#include <QBuffer>
#include <QClipboard>
#include <QCloseEvent>
#include <QCursor>
#include <QDateTime>
#include <QDir>
#include <QEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QFont>
#include <QGuiApplication>
#include <QIODevice>
#include <QKeyEvent>
#include <QLineEdit>
#include <QMessageBox>
#include <QMimeData>
#include <QMouseEvent>
#include <QPaintEvent>
#include <QPainter>
#include <QPalette>
#include <QPolygonF>
#include <QResizeEvent>
#include <QScreen>
#include <QStandardPaths>
#include <QTimer>

#include <algorithm>
#include <cmath>

namespace {

QPoint pointerPos(QMouseEvent *event)
{
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    return event->position().toPoint();
#else
    return event->pos();
#endif
}

} // namespace

AnnotationEditor::AnnotationEditor(const QImage &image, QWidget *parent)
    : QDialog(parent),
      m_base(image),
      m_drawing(false),
      m_tool(ToolRect),
      m_color(QColor(230, 60, 60)),
      m_lineWidth(3.0),
      m_hoveredId(0),
      m_uiScale(1.0),
      m_scale(1.0),
      m_windowDragging(false),
      m_textEdit(nullptr),
      m_textIndex(-1),
      m_statusTimer(nullptr)
{
    if (m_base.format() != QImage::Format_ARGB32_Premultiplied)
        m_base = m_base.convertToFormat(QImage::Format_ARGB32_Premultiplied);

    // 无边框窗口：工具栏空白处 / 画布外的深色区域可拖动，双击最大化。
    // 用 Qt 实现这些行为只需几个事件处理器，不需要任何平台原生代码。
    setWindowFlags(Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint | Qt::Dialog);
    setWindowTitle(QStringLiteral("截图编辑 - Listery"));
    setFocusPolicy(Qt::StrongFocus);
    setMouseTracking(true);

    QRect available;
    QScreen *screen = QGuiApplication::primaryScreen();
    if (screen != nullptr)
        available = screen->availableGeometry();
    if (available.isEmpty())
        available = QRect(0, 0, 1024, 768);

    const int margin = 16;
    const int toolbarHeight = 56;
    const int maxWidth = available.width() - margin * 2;
    const int maxHeight = available.height() - toolbarHeight - margin * 2;
    qreal fit = 1.0;
    if (!m_base.isNull() && m_base.width() > 0 && m_base.height() > 0) {
        fit = std::min(1.0, std::min(static_cast<qreal>(maxWidth) / m_base.width(),
                                     static_cast<qreal>(maxHeight) / m_base.height()));
    }
    if (fit <= 0.0)
        fit = 1.0;
    const int imageWidth = std::max(1, qRound(m_base.width() * fit));
    const int imageHeight = std::max(1, qRound(m_base.height() * fit));
    const int windowWidth = std::min(std::max(imageWidth + margin * 2, 860),
                                     available.width());
    const int windowHeight = std::min(toolbarHeight + imageHeight + margin * 2,
                                      available.height());
    setGeometry(available.left() + (available.width() - windowWidth) / 2,
                available.top() + (available.height() - windowHeight) / 2,
                windowWidth, windowHeight);
    relayout();
}

AnnotationEditor::~AnnotationEditor()
{
}

QImage AnnotationEditor::resultImage() const
{
    QImage result = m_base;
    if (result.isNull())
        return result;
    if (result.format() != QImage::Format_ARGB32_Premultiplied)
        result = result.convertToFormat(QImage::Format_ARGB32_Premultiplied);

    QPainter painter(&result);
    painter.setRenderHint(QPainter::Antialiasing);
    for (int i = 0; i < m_annotations.size(); ++i)
        drawAnnotation(painter, m_annotations.at(i));
    painter.end();
    return result;
}

void AnnotationEditor::relayout()
{
    // 按钮布局按 860 逻辑像素设计；窗口较窄时整体等比缩小，避免按钮溢出。
    m_uiScale = std::min(1.0, static_cast<qreal>(width()) / 860.0);
    if (m_uiScale <= 0.0)
        m_uiScale = 0.3;
    m_toolbarRect = QRect(0, 0, width(), std::max(24, qRound(56 * m_uiScale)));

    const int margin = qRound(16 * m_uiScale);
    const int availableWidth = width() - margin * 2;
    const int availableHeight = height() - m_toolbarRect.height() - margin * 2;
    qreal fit = 1.0;
    if (!m_base.isNull() && m_base.width() > 0 && m_base.height() > 0) {
        fit = std::min(1.0, std::min(static_cast<qreal>(availableWidth) / m_base.width(),
                                     static_cast<qreal>(availableHeight) / m_base.height()));
    }
    if (fit <= 0.0)
        fit = 1.0;
    m_scale = fit;
    const int imageWidth = std::max(1, qRound(m_base.width() * fit));
    const int imageHeight = std::max(1, qRound(m_base.height() * fit));
    m_imageRect = QRect((width() - imageWidth) / 2,
                        m_toolbarRect.height() + margin
                            + std::max(0, (availableHeight - imageHeight) / 2),
                        imageWidth, imageHeight);

    layoutToolbar();
    repositionTextEdit();
}

void AnnotationEditor::layoutToolbar()
{
    m_buttons.clear();
    const qreal ui = m_uiScale;
    int x = qRound(12 * ui);
    const int y = qRound(11 * ui);
    const int h = qRound(34 * ui);

    const QString toolLabels[5] = {
        QStringLiteral("矩形"), QStringLiteral("椭圆"), QStringLiteral("箭头"),
        QStringLiteral("画笔"), QStringLiteral("文字")
    };
    for (int i = 0; i < 5; ++i) {
        Button button;
        button.id = IdToolRect + i;
        button.kind = ButtonTool;
        button.label = toolLabels[i];
        button.rect = QRect(x, y, qRound(54 * ui), h);
        m_buttons.append(button);
        x += qRound(54 * ui) + qRound(6 * ui);
    }

    x += qRound(6 * ui);
    const QColor colors[6] = {
        QColor(230, 60, 60), QColor(255, 190, 0), QColor(60, 190, 90),
        QColor(60, 130, 240), QColor(255, 255, 255), QColor(30, 30, 30)
    };
    const int colorSize = qRound(26 * ui);
    for (int i = 0; i < 6; ++i) {
        Button button;
        button.id = IdColorBase + i;
        button.kind = ButtonColor;
        button.color = colors[i];
        button.rect = QRect(x, y + (h - colorSize) / 2, colorSize, colorSize);
        m_buttons.append(button);
        x += colorSize + qRound(5 * ui);
    }

    x += qRound(8 * ui);
    const int widthSize = qRound(30 * ui);
    for (int i = 0; i < 3; ++i) {
        Button button;
        button.id = IdWidthBase + i;
        button.kind = ButtonWidth;
        button.rect = QRect(x, y, widthSize, h);
        m_buttons.append(button);
        x += widthSize + qRound(5 * ui);
    }

    x += qRound(8 * ui);
    const QString actionLabels[4] = {
        QStringLiteral("撤销"), QStringLiteral("保存"),
        QStringLiteral("复制"), QStringLiteral("关闭")
    };
    const int actionIds[4] = { IdUndo, IdSave, IdCopy, IdClose };
    for (int i = 0; i < 4; ++i) {
        Button button;
        button.id = actionIds[i];
        button.kind = ButtonAction;
        button.label = actionLabels[i];
        button.rect = QRect(x, y, qRound(54 * ui), h);
        m_buttons.append(button);
        x += qRound(54 * ui) + qRound(6 * ui);
    }
}

AnnotationEditor::Button *AnnotationEditor::buttonAt(const QPoint &pos)
{
    for (int i = 0; i < m_buttons.size(); ++i) {
        if (m_buttons[i].rect.contains(pos))
            return &m_buttons[i];
    }
    return nullptr;
}

QPointF AnnotationEditor::clientToImage(const QPoint &pos) const
{
    qreal x = 0.0;
    qreal y = 0.0;
    if (m_scale > 0.0) {
        x = (pos.x() - m_imageRect.left()) / m_scale;
        y = (pos.y() - m_imageRect.top()) / m_scale;
    }
    return QPointF(qBound(0.0, x, static_cast<qreal>(m_base.width())),
                   qBound(0.0, y, static_cast<qreal>(m_base.height())));
}

qreal AnnotationEditor::widthForButton(int id)
{
    if (id == IdWidthBase)
        return 2.0;
    if (id == IdWidthBase + 1)
        return 4.0;
    return 7.0;
}

void AnnotationEditor::drawAnnotation(QPainter &painter,
                                      const Annotation &annotation) const
{
    QPen pen(annotation.color, annotation.width);
    pen.setCapStyle(Qt::RoundCap);
    pen.setJoinStyle(Qt::RoundJoin);
    painter.setPen(pen);
    painter.setBrush(Qt::NoBrush);

    switch (annotation.tool) {
    case ToolRect:
        if (annotation.rect.width() > 0.0 && annotation.rect.height() > 0.0)
            painter.drawRect(annotation.rect);
        break;
    case ToolEllipse:
        if (annotation.rect.width() > 0.0 && annotation.rect.height() > 0.0)
            painter.drawEllipse(annotation.rect);
        break;
    case ToolArrow: {
        if (annotation.points.size() < 2)
            break;
        const QPointF from = annotation.points.at(0);
        const QPointF to = annotation.points.at(1);
        painter.drawLine(from, to);
        const qreal dx = to.x() - from.x();
        const qreal dy = to.y() - from.y();
        const qreal length = std::sqrt(dx * dx + dy * dy);
        if (length > 1.0) {
            const qreal ux = dx / length;
            const qreal uy = dy / length;
            const qreal head = std::max(12.0, annotation.width * 4.0);
            const QPointF base(to.x() - ux * head, to.y() - uy * head);
            const QPointF left(base.x() - uy * head * 0.5,
                               base.y() + ux * head * 0.5);
            const QPointF right(base.x() + uy * head * 0.5,
                                base.y() - ux * head * 0.5);
            QPolygonF triangle;
            triangle << to << left << right;
            painter.setBrush(annotation.color);
            painter.setPen(Qt::NoPen);
            painter.drawPolygon(triangle);
        }
        break;
    }
    case ToolPen:
        if (annotation.points.size() >= 2)
            painter.drawPolyline(annotation.points.constData(),
                                 annotation.points.size());
        else if (annotation.points.size() == 1)
            painter.drawLine(annotation.points.at(0), annotation.points.at(0));
        break;
    case ToolText:
        if (!annotation.text.isEmpty()) {
            QFont font;
            font.setPixelSize(qMax(10, qRound(annotation.fontSize)));
            painter.setFont(font);
            painter.setPen(annotation.color);
            painter.setBrush(Qt::NoBrush);
            painter.drawText(annotation.textPos, annotation.text);
        }
        break;
    }
}

bool AnnotationEditor::annotationValid(const Annotation &annotation)
{
    switch (annotation.tool) {
    case ToolRect:
    case ToolEllipse:
        return annotation.rect.width() >= 2.0 && annotation.rect.height() >= 2.0;
    case ToolArrow:
        return annotation.points.size() >= 2
               && std::sqrt(std::pow(annotation.points.at(0).x()
                                         - annotation.points.at(1).x(), 2.0)
                            + std::pow(annotation.points.at(0).y()
                                           - annotation.points.at(1).y(), 2.0)) >= 3.0;
    case ToolPen:
        return annotation.points.size() >= 2;
    case ToolText:
        return !annotation.text.isEmpty();
    }
    return false;
}

void AnnotationEditor::paintEvent(QPaintEvent *)
{
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setRenderHint(QPainter::SmoothPixmapTransform);

    painter.fillRect(rect(), QColor(32, 33, 36));
    if (!m_base.isNull()) {
        painter.drawImage(m_imageRect, m_base);
        painter.setPen(QPen(QColor(70, 72, 78), 1));
        painter.setBrush(Qt::NoBrush);
        painter.drawRect(m_imageRect.adjusted(0, 0, -1, -1));

        painter.save();
        painter.translate(m_imageRect.topLeft());
        painter.scale(m_scale, m_scale);
        for (int i = 0; i < m_annotations.size(); ++i) {
            // 正在编辑的文字由叠在画布上的 QLineEdit 显示，避免重影。
            if (m_textEdit != nullptr && i == m_textIndex)
                continue;
            drawAnnotation(painter, m_annotations.at(i));
        }
        if (m_drawing)
            drawAnnotation(painter, m_current);
        painter.restore();
    }

    // 顶部工具栏。
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor(38, 39, 43));
    painter.drawRect(m_toolbarRect);
    painter.setPen(QPen(QColor(58, 60, 66), 1));
    painter.setBrush(Qt::NoBrush);
    painter.drawLine(0, m_toolbarRect.bottom() - 1, width(), m_toolbarRect.bottom() - 1);

    for (int i = 0; i < m_buttons.size(); ++i) {
        const Button &button = m_buttons.at(i);
        bool active = false;
        if (button.kind == ButtonTool)
            active = (button.id - IdToolRect == static_cast<int>(m_tool));
        else if (button.kind == ButtonColor)
            active = (button.color == m_color);
        else if (button.kind == ButtonWidth)
            active = std::fabs(m_lineWidth - widthForButton(button.id)) < 0.01;
        const bool hover = button.id == m_hoveredId;

        if (button.kind == ButtonColor) {
            painter.setPen(Qt::NoPen);
            painter.setBrush(button.color);
            painter.drawEllipse(button.rect);
            painter.setBrush(Qt::NoBrush);
            QPen ring(active ? QColor(42, 130, 218) : QColor(92, 94, 100),
                      active ? 3.0 * m_uiScale : 1.0);
            painter.setPen(ring);
            painter.drawEllipse(button.rect);
        } else if (button.kind == ButtonWidth) {
            if (active || hover) {
                painter.setPen(Qt::NoPen);
                painter.setBrush(active ? QColor(42, 130, 218) : QColor(60, 62, 68));
                painter.drawRoundedRect(button.rect, 6 * m_uiScale, 6 * m_uiScale);
            }
            painter.setPen(QPen(QColor(240, 240, 240), widthForButton(button.id)));
            painter.setBrush(Qt::NoBrush);
            const int inset = qRound(6 * m_uiScale);
            painter.drawLine(button.rect.left() + inset, button.rect.center().y(),
                             button.rect.right() - inset, button.rect.center().y());
        } else {
            if (active || hover) {
                painter.setPen(Qt::NoPen);
                painter.setBrush(active ? QColor(42, 130, 218) : QColor(60, 62, 68));
                painter.drawRoundedRect(button.rect, 6 * m_uiScale, 6 * m_uiScale);
            }
            painter.setPen(QColor(240, 240, 240));
            painter.setBrush(Qt::NoBrush);
            painter.drawText(button.rect, Qt::AlignCenter, button.label);
        }
    }

    if (!m_status.isEmpty()) {
        const int w = qRound(340 * m_uiScale);
        const int h = qRound(38 * m_uiScale);
        const QRect toast(width() / 2 - w / 2, height() - qRound(62 * m_uiScale), w, h);
        painter.setPen(QPen(QColor(255, 255, 255, 80), 1));
        painter.setBrush(QColor(20, 22, 26, 235));
        painter.drawRoundedRect(toast, 8, 8);
        painter.setPen(QColor(245, 245, 245));
        painter.setBrush(Qt::NoBrush);
        painter.drawText(toast, Qt::AlignCenter, m_status);
    }
}

void AnnotationEditor::resizeEvent(QResizeEvent *event)
{
    QDialog::resizeEvent(event);
    relayout();
}

void AnnotationEditor::mousePressEvent(QMouseEvent *event)
{
    commitText();
    if (event->button() != Qt::LeftButton)
        return;
    const QPoint pos = pointerPos(event);

    Button *button = buttonAt(pos);
    if (button != nullptr) {
        switch (button->id) {
        case IdToolRect: m_tool = ToolRect; break;
        case IdToolEllipse: m_tool = ToolEllipse; break;
        case IdToolArrow: m_tool = ToolArrow; break;
        case IdToolPen: m_tool = ToolPen; break;
        case IdToolText: m_tool = ToolText; break;
        case IdUndo: undo(); break;
        case IdSave: saveImage(); break;
        case IdCopy: copyImage(); break;
        case IdClose: accept(); break;
        default:
            if (button->id >= IdColorBase && button->id < IdColorBase + 6)
                m_color = button->color;
            else if (button->id >= IdWidthBase && button->id < IdWidthBase + 3)
                m_lineWidth = widthForButton(button->id);
            break;
        }
        update();
        return;
    }

    if (!m_imageRect.contains(pos)) {
        // 工具栏空白处 / 画布外的深色区域：拖动无边框窗口。
        m_windowDragging = true;
        m_dragWindowStart = QCursor::pos();
        m_windowPosStart = QWidget::pos();
        return;
    }

    const QPointF imagePos = clientToImage(pos);
    if (m_tool == ToolText) {
        startTextEdit(imagePos);
        return;
    }

    m_drawing = true;
    m_dragStartPos = pos;
    m_current = Annotation();
    m_current.tool = m_tool;
    m_current.color = m_color;
    m_current.width = m_lineWidth;
    m_current.rect = QRectF(imagePos, QSizeF(0, 0));
    if (m_tool == ToolArrow || m_tool == ToolPen)
        m_current.points.append(imagePos);
    grabMouse();
    update();
}

void AnnotationEditor::mouseMoveEvent(QMouseEvent *event)
{
    const QPoint pos = pointerPos(event);
    Button *button = buttonAt(pos);
    const int hovered = button != nullptr ? button->id : 0;
    if (hovered != m_hoveredId) {
        m_hoveredId = hovered;
        update();
    }

    if (m_windowDragging) {
        move(m_windowPosStart + QCursor::pos() - m_dragWindowStart);
        return;
    }

    const Qt::CursorShape shape =
            (button != nullptr || !m_imageRect.contains(pos))
            ? Qt::ArrowCursor : Qt::CrossCursor;
    if (cursor().shape() != shape)
        setCursor(shape);

    if (!m_drawing)
        return;

    const QPointF imagePos = clientToImage(pos);
    switch (m_tool) {
    case ToolRect:
    case ToolEllipse:
        m_current.rect = QRectF(clientToImage(m_dragStartPos), imagePos).normalized();
        break;
    case ToolArrow:
        if (m_current.points.size() >= 2)
            m_current.points[1] = imagePos;
        else
            m_current.points.append(imagePos);
        break;
    case ToolPen:
        if (m_current.points.isEmpty()
            || std::sqrt(std::pow(m_current.points.last().x() - imagePos.x(), 2.0)
                         + std::pow(m_current.points.last().y() - imagePos.y(), 2.0)) >= 1.5)
            m_current.points.append(imagePos);
        break;
    case ToolText:
        break;
    }
    update();
}

void AnnotationEditor::mouseReleaseEvent(QMouseEvent *)
{
    if (m_windowDragging) {
        m_windowDragging = false;
        return;
    }
    if (!m_drawing)
        return;
    m_drawing = false;
    releaseMouse();
    if (annotationValid(m_current))
        m_annotations.append(m_current);
    m_current = Annotation();
    update();
}

void AnnotationEditor::mouseDoubleClickEvent(QMouseEvent *event)
{
    const QPoint pos = pointerPos(event);
    if (buttonAt(pos) != nullptr || m_imageRect.contains(pos)) {
        QDialog::mouseDoubleClickEvent(event);
        return;
    }
    if (isMaximized())
        showNormal();
    else
        showMaximized();
}

void AnnotationEditor::keyPressEvent(QKeyEvent *event)
{
    if (m_textEdit != nullptr && m_textEdit->hasFocus()) {
        // 文字输入期间 Ctrl+S 仍然可用，其余按键交给 QLineEdit / 输入法。
        if ((event->modifiers() & Qt::ControlModifier) && event->key() == Qt::Key_S) {
            commitText();
            saveImage();
            return;
        }
        QDialog::keyPressEvent(event);
        return;
    }

    const bool ctrl = (event->modifiers() & Qt::ControlModifier) != 0;
    if (ctrl) {
        switch (event->key()) {
        case Qt::Key_Z: undo(); return;
        case Qt::Key_C: copyImage(); return;
        case Qt::Key_S: saveImage(); return;
        default: break;
        }
    }

    switch (event->key()) {
    case Qt::Key_Escape: accept(); break;
    case Qt::Key_R: m_tool = ToolRect; break;
    case Qt::Key_E: m_tool = ToolEllipse; break;
    case Qt::Key_A: m_tool = ToolArrow; break;
    case Qt::Key_P: m_tool = ToolPen; break;
    case Qt::Key_T: m_tool = ToolText; break;
    default: QDialog::keyPressEvent(event); return;
    }
    update();
}

bool AnnotationEditor::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == m_textEdit && event->type() == QEvent::KeyPress) {
        QKeyEvent *key = static_cast<QKeyEvent *>(event);
        if (key->key() == Qt::Key_Return || key->key() == Qt::Key_Enter) {
            commitText();
            return true;
        }
        if (key->key() == Qt::Key_Escape) {
            cancelText();
            return true;
        }
    }
    return QDialog::eventFilter(watched, event);
}

void AnnotationEditor::closeEvent(QCloseEvent *event)
{
    commitText();
    QDialog::closeEvent(event);
}

void AnnotationEditor::showStatus(const QString &text)
{
    m_status = text;
    if (m_statusTimer == nullptr) {
        m_statusTimer = new QTimer(this);
        m_statusTimer->setSingleShot(true);
        connect(m_statusTimer, &QTimer::timeout, this, [this]() {
            m_status.clear();
            update();
        });
    }
    m_statusTimer->start(2500);
    update();
}

void AnnotationEditor::undo()
{
    if (m_textEdit != nullptr && m_textIndex >= 0) {
        cancelText();
        return;
    }
    if (!m_annotations.isEmpty())
        m_annotations.remove(m_annotations.size() - 1);
    update();
}

void AnnotationEditor::saveImage()
{
    const QImage image = resultImage();
    if (image.isNull()) {
        QMessageBox::warning(this, QStringLiteral("Listery 截图"),
                             QStringLiteral("无法生成图片，保存失败。"));
        return;
    }

    const QString pictureDir = QStandardPaths::writableLocation(
                QStandardPaths::PicturesLocation);
    const QString defaultName = QDateTime::currentDateTime().toString(
                QStringLiteral("'截图_'yyyyMMdd_HHmmss'.png'"));
    const QString filters = QStringLiteral(
                "PNG 图片 (*.png);;JPEG 图片 (*.jpg *.jpeg);;BMP 图片 (*.bmp)");
    QString selectedFilter;
    const QString path = QFileDialog::getSaveFileName(
                this, QStringLiteral("保存截图"),
                QDir(pictureDir).filePath(defaultName), filters, &selectedFilter);
    if (path.isEmpty())
        return;

    QString format = QStringLiteral("PNG");
    const QString suffix = QFileInfo(path).suffix().toLower();
    if (suffix == QLatin1String("jpg") || suffix == QLatin1String("jpeg"))
        format = QStringLiteral("JPEG");
    else if (suffix == QLatin1String("bmp"))
        format = QStringLiteral("BMP");
    else if (selectedFilter.contains(QStringLiteral("JPEG")))
        format = QStringLiteral("JPEG");
    else if (selectedFilter.contains(QStringLiteral("BMP")))
        format = QStringLiteral("BMP");

    // JPEG 质量 92；PNG / BMP 传 -1 使用默认压缩级别。
    const int quality = (format == QLatin1String("JPEG")) ? 92 : -1;
    if (!image.save(path, format.toUtf8().constData(), quality)) {
        QMessageBox::warning(this, QStringLiteral("Listery 截图"),
                             QStringLiteral("无法保存图片，请检查路径和写入权限。"));
        showStatus(QStringLiteral("保存失败"));
        return;
    }
    showStatus(QStringLiteral("已保存：") + QFileInfo(path).fileName());
}

void AnnotationEditor::copyImage()
{
    const QImage image = resultImage();
    if (image.isNull()) {
        showStatus(QStringLiteral("复制失败：无法生成图片"));
        return;
    }

    // 同时提供 Qt image、PNG、BMP 三种表示，最大程度兼容各类粘贴目标。
    QMimeData *mime = new QMimeData();
    mime->setImageData(image);
    QByteArray pngBytes;
    QBuffer pngBuffer(&pngBytes);
    pngBuffer.open(QIODevice::WriteOnly);
    image.save(&pngBuffer, "PNG");
    pngBuffer.close();
    mime->setData(QStringLiteral("image/png"), pngBytes);
    QByteArray bmpBytes;
    QBuffer bmpBuffer(&bmpBytes);
    bmpBuffer.open(QIODevice::WriteOnly);
    image.save(&bmpBuffer, "BMP");
    bmpBuffer.close();
    mime->setData(QStringLiteral("image/bmp"), bmpBytes);

    QClipboard *clipboard = QApplication::clipboard();
    if (clipboard == nullptr) {
        delete mime;
        showStatus(QStringLiteral("复制失败：剪贴板不可用"));
        return;
    }
    clipboard->setMimeData(mime, QClipboard::Clipboard);
    showStatus(QStringLiteral("已复制到剪贴板"));
}

void AnnotationEditor::startTextEdit(const QPointF &imagePos)
{
    Annotation annotation;
    annotation.tool = ToolText;
    annotation.color = m_color;
    annotation.width = m_lineWidth;
    annotation.textPos = imagePos;
    annotation.fontSize = std::max(16.0,
                                   static_cast<qreal>(m_base.width()) * 0.018);
    m_annotations.append(annotation);
    m_textIndex = m_annotations.size() - 1;

    if (m_textEdit == nullptr) {
        m_textEdit = new QLineEdit(this);
        m_textEdit->setFrame(false);
        // 透明输入框：文字颜色跟随当前标注色，画布负责画其余标注。
        m_textEdit->setStyleSheet(QStringLiteral(
                    "QLineEdit { background: transparent; border: none; padding: 0px; }"));
        m_textEdit->installEventFilter(this);
    }
    m_textEdit->clear();
    QFont font = m_textEdit->font();
    font.setPixelSize(qMax(10, qRound(annotation.fontSize * m_scale)));
    m_textEdit->setFont(font);
    QPalette palette = m_textEdit->palette();
    palette.setColor(QPalette::Text, annotation.color);
    m_textEdit->setPalette(palette);
    repositionTextEdit();
    m_textEdit->show();
    m_textEdit->raise();
    m_textEdit->setFocus();
    showStatus(QStringLiteral("输入文字：回车确认，Esc 取消，Ctrl+V 粘贴"));
}

void AnnotationEditor::repositionTextEdit()
{
    if (m_textEdit == nullptr || m_textIndex < 0
        || m_textIndex >= m_annotations.size())
        return;
    const Annotation &annotation = m_annotations.at(m_textIndex);
    int x = m_imageRect.left() + qRound(annotation.textPos.x() * m_scale);
    const int y = m_imageRect.top() + qRound(annotation.textPos.y() * m_scale);
    const int height = qMax(20, qRound(annotation.fontSize * m_scale * 1.5));
    x = qBound(m_imageRect.left(), x, qMax(m_imageRect.left(), width() - 40));
    const int available = width() - x - 2;
    const int textWidth = qMax(60, qMin(available, m_imageRect.right() - x + 40));
    m_textEdit->setGeometry(x, y, qMax(20, textWidth), height);
}

void AnnotationEditor::commitText()
{
    if (m_textEdit == nullptr || m_textIndex < 0)
        return;
    const QString text = m_textEdit->text();
    if (m_textIndex < m_annotations.size()) {
        m_annotations[m_textIndex].text = text;
        if (text.isEmpty())
            m_annotations.remove(m_textIndex);
    }
    m_textEdit->clear();
    m_textEdit->hide();
    m_textIndex = -1;
    update();
}

void AnnotationEditor::cancelText()
{
    if (m_textEdit == nullptr || m_textIndex < 0)
        return;
    if (m_textIndex < m_annotations.size())
        m_annotations.remove(m_textIndex);
    m_textEdit->clear();
    m_textEdit->hide();
    m_textIndex = -1;
    update();
}
