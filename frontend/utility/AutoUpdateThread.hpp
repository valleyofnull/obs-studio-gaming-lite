#pragma once

#include <QPointer>
#include <QProgressDialog>
#include <QThread>

#include <atomic>

class AutoUpdateThread : public QThread {
	Q_OBJECT

	bool manualUpdate;
	bool repairMode;
	std::atomic<bool> cancelRequested{false};
	QPointer<QProgressDialog> progressDlg;

	virtual void run() override;

	void info(const QString &title, const QString &text);
	void showProgress(const QString &title, const QString &label);
	void updateProgress(int percent, const QString &label);
	void closeProgress();
	bool checkCanRestartNow(const QString &tagName);

private slots:
	void infoMsg(const QString &title, const QString &text);
	void showProgressSlot(const QString &title, const QString &label);
	void updateProgressSlot(int percent, const QString &label);
	void closeProgressSlot();
	bool checkCanRestartNowSlot(const QString &tagName);

public:
	AutoUpdateThread(bool manualUpdate_, bool repairMode_ = false)
		: manualUpdate(manualUpdate_),
		  repairMode(repairMode_)
	{
	}

	void requestCancel() { cancelRequested.store(true, std::memory_order_relaxed); }
	bool isCancelled() const { return cancelRequested.load(std::memory_order_relaxed); }
};
