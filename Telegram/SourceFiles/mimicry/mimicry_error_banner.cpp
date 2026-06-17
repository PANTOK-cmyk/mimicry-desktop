/*
This file is part of Mimicry,
a Telegram Desktop modification.
*/
#include "mimicry/mimicry_error_banner.h"

#include "ui/painter.h"
#include "ui/widgets/labels.h"
#include "ui/widgets/buttons.h"
#include "styles/style_mimicry.h"

#include <QResizeEvent>
#include <QtGui/QTextLayout>
#include <QtGui/QTextOption>

namespace Mimicry {

MimicryErrorBanner::MimicryErrorBanner(QWidget *parent)
: RpWidget(parent)
, _close(this, st::mimicryErrorBannerClose) {
	_close->show();
}

rpl::producer<> MimicryErrorBanner::closeClicks() const {
	return _close->clicks() | rpl::to_empty;
}

int MimicryErrorBanner::contentHeight(int forWidth) {
	return 68;
}

void MimicryErrorBanner::updateInnerGeometry() {
	if (width() <= 0 || height() <= 0) return;
	_close->moveToRight(8, 12, width());
}

void MimicryErrorBanner::resizeEvent(QResizeEvent *e) {
	RpWidget::resizeEvent(e);
	updateInnerGeometry();
}

void MimicryErrorBanner::paintEvent(QPaintEvent *e) {
	Painter p(this);
	if (!p.isActive()) return;
	p.setRenderHint(QPainter::Antialiasing);

	p.setBrush(st::boxBg);
	auto border = st::windowFg->c;
	border.setAlphaF(0.4);
	const auto pw = 1.5;
	const auto half = pw / 2.0;
	p.setPen(QPen(border, pw));
	p.drawRoundedRect(QRectF(rect()).adjusted(half, half, -half, -half), st::mimicryErrorBannerRadius, st::mimicryErrorBannerRadius);

	const auto iconY = 12; 
	const auto iconX = 12;
	st::mimicryErrorBannerWarningIcon.paint(p, iconX, iconY, width());

	const auto textLeft = iconX + st::mimicryErrorBannerIconSize + 8;
	const auto textWidth = width() - textLeft - _close->width() - 8;

	const auto titleFont = st::mimicryErrorBannerTitle.style.font;
	const auto titleText = u"Connection Error"_q;
	const auto titleFitsOneLine = (titleFont->width(titleText) <= textWidth);
	const auto displayTitle = titleFitsOneLine
		? titleText
		: titleFont->elided(titleText, textWidth);
	p.setPen(st::windowSubTextFg);
	p.setFont(titleFont);
	p.drawText(textLeft, 12 + titleFont->ascent, displayTitle);

	const auto descFont = st::mimicryErrorBannerDescription.style.font;
	const auto descText = u"Server unreachable. Is the Python script running?"_q;
	const auto lineHeight = descFont->height;
	const auto descY = 30;

	p.setPen(st::windowFg);
	p.setFont(descFont);

	QTextLayout layout(descText);
	layout.setFont(descFont->f);
	layout.setCacheEnabled(true);
	QTextOption opt;
	opt.setWrapMode(QTextOption::WordWrap);
	layout.setTextOption(opt);
	layout.beginLayout();

	QTextLine line0 = layout.createLine();
	if (!line0.isValid()) {
		layout.endLayout();
		return;
	}
	line0.setLineWidth(textWidth);

	QTextLine line1 = layout.createLine();
	if (!line1.isValid()) {
		layout.endLayout();
		p.drawText(textLeft, descY + descFont->ascent, descText.mid(line0.textStart(), line0.textLength()));
		return;
	}
	line1.setLineWidth(textWidth);

	QTextLine line2 = layout.createLine();
	layout.endLayout();

	QString line0Str = descText.mid(line0.textStart(), line0.textLength());
	QString line1Str;
	if (line2.isValid()) {
		const auto ellipsisWidth = descFont->width(u"..."_q);
		line1Str = descFont->elided(
			descText.mid(line1.textStart()),
			textWidth - ellipsisWidth);
	} else {
		line1Str = descText.mid(line1.textStart(), line1.textLength());
	}

	p.drawText(textLeft, descY + descFont->ascent, line0Str);
	p.drawText(textLeft, descY + lineHeight + descFont->ascent, line1Str);
}

} // namespace Mimicry