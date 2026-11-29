#include "dock.hpp"

#include <obs-module.h>

#include <QHBoxLayout>
#include <QSignalBlocker>

#include "toy_ble.hpp"

namespace lovense {

LovenseDock::LovenseDock(toy::ToyManager *toys, std::function<bool()> alive,
			 std::function<bool()> relay_ok,
			 std::function<bool()> connectpc_ok, QWidget *parent)
	: QWidget(parent), toys_(toys), alive_(std::move(alive)),
	  relay_ok_(std::move(relay_ok)), connectpc_ok_(std::move(connectpc_ok))
{
	auto *root = new QVBoxLayout(this);
	root->setContentsMargins(8, 8, 8, 8);
	root->setSpacing(6);

	endpoints_ = new QLabel(this);
	endpoints_->setStyleSheet("color: #bbb;");
	summary_ = new QLabel(this);
	stop_all_ = new QPushButton("Stop all toys", this);
	stop_all_->setToolTip("Vibrate:0 on every connected toy");
	stop_all_->setEnabled(false);

	rows_layout_ = new QVBoxLayout;
	rows_layout_->setSpacing(4);

	root->addWidget(endpoints_);
	root->addWidget(summary_);
	root->addLayout(rows_layout_);
	root->addWidget(stop_all_);
	root->addStretch(1);

	connect(stop_all_, &QPushButton::clicked, this, [this] {
		// refresh() is alive_-guarded; a deferred click must be too,
		// or it can dereference a ToyManager that obs_module_unload()
		// already reset.
		if (alive_ && !alive_())
			return;
		if (toys_)
			toys_->stop_all();
	});

	connect(&timer_, &QTimer::timeout, this, [this] { refresh(); });
	timer_.start(1000);
	refresh();
}

void LovenseDock::refresh()
{
	if (alive_ && !alive_())
		return;
	const bool relay = relay_ok_ && relay_ok_();
	const bool connectpc = connectpc_ok_ && connectpc_ok_();
	endpoints_->setText(QString("Endpoints: 11000 relay %1 · 20010 toys %2")
				    .arg(relay ? "✓" : "✗",
					 connectpc ? "✓" : "✗"));

	std::vector<toy::State> states;
	if (toys_)
		states = toys_->snapshot_all();
	sync_rows();

	if (states.empty()) {
		summary_->setText(QString("No toys connected — scanning…"));
		stop_all_->setEnabled(false);
		return;
	}
	int min_battery = 100;
	for (const auto &state : states)
		if (state.battery >= 0 && state.battery < min_battery)
			min_battery = state.battery;
	summary_->setText(QString("%1 toy%2 connected%3")
				  .arg(states.size())
				  .arg(states.size() == 1 ? "" : "s")
				  .arg(min_battery <= 100 &&
					       min_battery < 100
				       ? QString(" · lowest battery %1%")
						 .arg(min_battery)
				       : QString()));
	stop_all_->setEnabled(true);

	// Update existing rows in place.
	for (const auto &state : states) {
		auto lit = labels_.find(state.id);
		auto sit = sliders_.find(state.id);
		if (lit == labels_.end() || sit == sliders_.end())
			continue;
		lit->second->setText(
			QString("● %1 · %2%3")
				.arg(QString::fromStdString(state.model),
				     QString::fromStdString(state.id),
				     state.battery >= 0
					     ? QString(" · %1%").arg(
							       state.battery)
					     : QString()));
		if (!sit->second->isSliderDown() &&
		    sit->second->value() != state.level) {
			// Programmatic update: block the signal so the poll
			// doesn't re-send the old level as a user command.
			const QSignalBlocker blocker(sit->second);
			sit->second->setValue(state.level);
		}
	}
}

void LovenseDock::sync_rows()
{
	if (alive_ && !alive_())
		return;
	std::vector<toy::State> states =
		toys_ ? toys_->snapshot_all() : std::vector<toy::State>();

	// Drop rows for toys that went away.
	for (auto it = sliders_.begin(); it != sliders_.end();) {
		bool found = false;
		for (const auto &state : states)
			if (state.id == it->first)
				found = true;
		if (found) {
			++it;
			continue;
		}
		QWidget *row = it->second->parentWidget();
		rows_layout_->removeWidget(row);
		row->deleteLater();
		labels_.erase(it->first);
		it = sliders_.erase(it);
	}

	// Add rows for new toys.
	for (const auto &state : states) {
		if (sliders_.count(state.id))
			continue;
		auto *row = new QWidget(this);
		auto *layout = new QHBoxLayout(row);
		layout->setContentsMargins(0, 0, 0, 0);
		auto *label = new QLabel(row);
		auto *slider = new QSlider(Qt::Horizontal, row);
		slider->setRange(0, 20);
		slider->setValue(state.level);
		slider->setToolTip("Vibration level (0-20)");
		slider->setFocusPolicy(Qt::StrongFocus);
		layout->addWidget(label, 1);
		layout->addWidget(slider, 1);
		rows_layout_->addWidget(row);

		const std::string id = state.id;
		connect(slider, &QSlider::valueChanged, this,
			[this, id](int value) {
				if (alive_ && !alive_())
					return;
				if (toys_)
					toys_->set_level_for(id, value);
			});

		labels_[id] = label;
		sliders_[id] = slider;
	}
}

} // namespace lovense
