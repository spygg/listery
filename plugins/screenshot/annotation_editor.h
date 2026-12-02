/*
 * 标注编辑器 / Annotation editor
 *
 * 无边框可拖动窗口：顶部工具栏（矩形 / 椭圆 / 箭头 / 画笔 / 文字、
 * 颜色、线宽、撤销 / 保存 / 复制 / 关闭），画布上叠加标注，
 * 支持撤销、PNG/JPEG/BMP 保存与剪贴板复制。
 *
 * 文字工具用透明 QLineEdit 叠在画布上输入，天然支持中文输入法组字与粘贴。
 */

#ifndef LISTERY_ANNOTATION_EDITOR_H
#define LISTERY_ANNOTATION_EDITOR_H

#include <QColor>
#include <QDialog>
#include <QImage>
#include <QPointF>
#include <QRectF>
#include <QString>
#include <QVector>

class QCloseEvent;
class QEvent;
class QKeyEvent;
class QLineEdit;
class QMouseEvent;
class QObject;
class QPaintEvent;
class QPainter;
class QResizeEvent;
class QTimer;

class AnnotationEditor : public QDialog
{
    Q_OBJECT

public:
    explicit AnnotationEditor(const QImage &image, QWidget *parent = nullptr);
    ~AnnotationEditor() override;

    /** 把标注画到原图上后的最终图片。 */
    QImage resultImage() const;

protected:
    void paintEvent(QPaintEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;
    void closeEvent(QCloseEvent *event) override;

private:
    enum Tool { ToolRect = 0, ToolEllipse, ToolArrow, ToolPen, ToolText };
    enum ButtonKind { ButtonTool, ButtonColor, ButtonWidth, ButtonAction };
    enum ButtonId {
        IdToolRect = 100, IdToolEllipse, IdToolArrow, IdToolPen, IdToolText,
        IdUndo = 200, IdSave, IdCopy, IdClose,
        IdColorBase = 300, IdWidthBase = 400
    };

    struct Annotation
    {
        Tool tool;
        QColor color;
        qreal width;
        QRectF rect;
        QVector<QPointF> points;
        QString text;
        QPointF textPos;
        qreal fontSize;

        Annotation()
            : tool(ToolRect), width(3.0), fontSize(28.0)
        {
        }
    };

    struct Button
    {
        QRect rect;
        int id;
        int kind;
        QString label;
        QColor color;
    };

    void relayout();
    void layoutToolbar();
    Button *buttonAt(const QPoint &pos);
    QPointF clientToImage(const QPoint &pos) const;
    void drawAnnotation(QPainter &painter, const Annotation &annotation) const;
    static bool annotationValid(const Annotation &annotation);
    static qreal widthForButton(int id);

    void showStatus(const QString &text);
    void saveImage();
    void copyImage();
    void undo();

    void startTextEdit(const QPointF &imagePos);
    void commitText();
    void cancelText();
    void repositionTextEdit();

    QImage m_base;
    QVector<Annotation> m_annotations;
    Annotation m_current;
    bool m_drawing;
    QPoint m_dragStartPos;

    Tool m_tool;
    QColor m_color;
    qreal m_lineWidth;

    QVector<Button> m_buttons;
    int m_hoveredId;
    qreal m_uiScale;
    QRect m_toolbarRect;
    QRect m_imageRect;
    qreal m_scale;

    bool m_windowDragging;
    QPoint m_dragWindowStart;
    QPoint m_windowPosStart;

    QLineEdit *m_textEdit;
    int m_textIndex;
    QTimer *m_statusTimer;
    QString m_status;
};

#endif // LISTERY_ANNOTATION_EDITOR_H
