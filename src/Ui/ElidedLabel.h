#pragma once

#include <QLabel>

/**
 * 宽度不够时自动省略的标签。
 * 面板宽度可以拖动之后，底栏的快捷键提示随时可能被挤窄：
 * 这里保留完整文本（sizeHint 仍按完整文本算，布局该留多少空间还留多少），
 * 真正显示时按实际宽度画省略号，而不是让 QLabel 生硬地截断半个字。
 */
class ElidedLabel : public QLabel
{
public:
    explicit ElidedLabel(const QString &text, QWidget *parent = nullptr);

    /** 设置完整文本（隐藏了 QLabel::setText，显示时按宽度自动省略）。 */
    void setText(const QString &text);
    /** 完整文本（不省略）。隐藏了 QLabel::text()。 */
    QString text() const { return m_fullText; }

    QSize sizeHint() const override;
    QSize minimumSizeHint() const override;

protected:
    void resizeEvent(QResizeEvent *event) override;

private:
    /** 按当前宽度重新算省略后的文本。 */
    void refreshElidedText();

    QString m_fullText;
};
