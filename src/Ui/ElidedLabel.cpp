#include "Ui/ElidedLabel.h"

#include <QFontMetrics>
#include <QResizeEvent>

namespace {
/** QLabel 自身的左右内边距（QLabel::margin 的默认值）。 */
const int kLabelMargin = 2;

/** 文本宽度：Qt 5.11 之前只有 width()。 */
int textWidth(const QFontMetrics &metrics, const QString &text)
{
#if QT_VERSION >= QT_VERSION_CHECK(5, 11, 0)
    return metrics.horizontalAdvance(text);
#else
    return metrics.width(text);
#endif
}
} // namespace

ElidedLabel::ElidedLabel(const QString &text, QWidget *parent)
    : QLabel(parent)
    , m_fullText(text)
{
    setText(text);
}

void ElidedLabel::setText(const QString &text)
{
    m_fullText = text;
    QLabel::setText(text);
    refreshElidedText();
}

QSize ElidedLabel::sizeHint() const
{
    // 仍按完整文本算：布局照旧为这段文字预留空间，面板够宽时一个字都不少。
    const QFontMetrics metrics(font());
    const int width = textWidth(metrics, m_fullText);
    return QSize(width + 2 * kLabelMargin + 2, metrics.height());
}

QSize ElidedLabel::minimumSizeHint() const
{
    // 最小宽度不按文本算：面板可以拖到很窄，底栏提示宁可省略也不能把窗口撑开。
    const QFontMetrics metrics(font());
    return QSize(0, metrics.height());
}

void ElidedLabel::resizeEvent(QResizeEvent *event)
{
    QLabel::resizeEvent(event);
    refreshElidedText();
}

void ElidedLabel::refreshElidedText()
{
    const QFontMetrics metrics(font());
    const int available = qMax(0, width() - 2 * kLabelMargin);
    const QString elided = metrics.elidedText(m_fullText, Qt::ElideRight, available);
    if (elided == QLabel::text())
        return;
    // 直接改 QLabel 的内部文本，绕过本类的 setText（否则会再次触发刷新）。
    QLabel::setText(elided);
    setToolTip(m_fullText);
}
