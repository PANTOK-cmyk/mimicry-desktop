/*
This file is part of Mimicry,
a Telegram Desktop modification.
*/
#pragma once

#include "ui/rp_widget.h"
#include "base/object_ptr.h"

namespace Ui {
class FlatLabel;
class IconButton;
} // namespace Ui

namespace Mimicry {

class MimicryErrorBanner final : public Ui::RpWidget {
public:
	MimicryErrorBanner(QWidget *parent);

	[[nodiscard]] rpl::producer<> closeClicks() const;

	int contentHeight(int forWidth);

private:
	void updateInnerGeometry();
	void resizeEvent(QResizeEvent *e) override;
	void paintEvent(QPaintEvent *e) override;

	object_ptr<Ui::FlatLabel> _title = { nullptr };
	object_ptr<Ui::FlatLabel> _description = { nullptr };
	object_ptr<Ui::IconButton> _close = { nullptr };
};

} // namespace Mimicry
