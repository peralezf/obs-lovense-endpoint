// OBS dock for the Lovense module: live toy status + vibration controls,
// endpoint status, stop-all. Poll-based (1 s QTimer) — no Qt signals cross
// the BLE threads.
#pragma once

#include <functional>
#include <map>
#include <string>

#include <QLabel>
#include <QPushButton>
#include <QSlider>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>

namespace lovense {
namespace toy {
class ToyManager;
}

class LovenseDock : public QWidget {
public:
	// alive() guards the poll against teardown races: the frontend may
	// defer dock deletion, so the timer can outlive the toy layer.
	LovenseDock(toy::ToyManager *toys, std::function<bool()> alive,
		    std::function<bool()> relay_ok,
		    std::function<bool()> connectpc_ok,
		    QWidget *parent = nullptr);

private:
	void refresh();
	void sync_rows();

	toy::ToyManager *toys_;
	std::function<bool()> alive_;
	std::function<bool()> relay_ok_;
	std::function<bool()> connectpc_ok_;

	QLabel *endpoints_;
	QLabel *summary_;
	QPushButton *stop_all_;
	QVBoxLayout *rows_layout_;
	// toy id -> row widgets
	std::map<std::string, QSlider *> sliders_;
	std::map<std::string, QLabel *> labels_;
	QTimer timer_;
};

} // namespace lovense
