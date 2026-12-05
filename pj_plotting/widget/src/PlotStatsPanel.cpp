// Copyright 2026 Davide Faconti
// SPDX-License-Identifier: MPL-2.0

#include "pj_plotting/PlotStatsPanel.h"

#include <qwt_plot_curve.h>
#include <qwt_text.h>

#include <QHeaderView>
#include <QRadioButton>
#include <QRectF>
#include <QShowEvent>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

#include "pj_base/types.hpp"
#include "pj_datastore/engine.hpp"
#include "pj_datastore/query.hpp"
#include "pj_datastore/reader.hpp"
#include "pj_plotting/PlotWidget.h"
#include "pj_runtime/CatalogModel.h"
#include "pj_runtime/SessionManager.h"
#include "pj_runtime/Time.h"
#include "pj_runtime/agent_tools/series_stats.hpp"
#include "ui_PlotStatsPanel.h"

using namespace Qt::StringLiterals;

namespace PJ {
namespace {

enum Column { kName, kCount, kMin, kMax, kMean, kStddev, kRate, kInvalid, kColumnCount };

constexpr int kViewChangeDelayMs = 100;
constexpr int kIngestDelayMs = 1000;
constexpr int kDefaultColumnWidth = 90;
constexpr int kNameColumnWidth = 240;

struct Row {
  QString name;
  bool hidden = false;
  // False when the curve has no datastore series to read (a placeholder, a vanished topic): shown as "no data".
  bool resolved = false;
  agent_tools::SeriesStats stats;
};

// One curve's samples over [x0, x1] (display seconds), or over all rows when `whole_series`. Samples are copied out
// under the engine lock and the statistics computed after it is released.
Row readRow(
    const PlotWidgetBase::CurveInfo& info, SessionManager& session, const CatalogModel& catalog, bool whole_series,
    double x0, double x1) {
  Row row;
  row.name = info.curve != nullptr ? info.curve->title().text() : info.source_name;
  row.hidden = info.curve != nullptr && !info.curve->isVisible();

  const auto descriptor = catalog.curveDescriptor(info.source_name);
  if (!descriptor.has_value()) {
    return row;
  }

  Range<Timestamp> range{.min = std::numeric_limits<Timestamp>::min(), .max = std::numeric_limits<Timestamp>::max()};
  if (whole_series) {
    // A derived series may still be replaying: a whole-series read finishes it first (pj_runtime invariant).
    session.dataEngine().awaitCompleteSeries(descriptor->topic_id);
  } else if (std::isfinite(x0) && std::isfinite(x1)) {
    // The offset is per dataset: curves of different datasets map the same display window to different raw times.
    const DisplayOffset offset = session.displayOffset(descriptor->dataset_id);
    const Timestamp raw_a = displaySecondsToRaw(fromAxisDouble(x0), offset);
    const Timestamp raw_b = displaySecondsToRaw(fromAxisDouble(x1), offset);
    range = Range<Timestamp>{.min = std::min(raw_a, raw_b), .max = std::max(raw_a, raw_b)};
  }

  std::vector<Timestamp> timestamps;
  std::vector<double> values;
  {
    auto series_or = session.createReader().series(descriptor->topic_id, descriptor->column_index);
    if (!series_or.has_value()) {
      return row;
    }
    auto cursor = series_or->samples(range);
    cursor.forEach([&](const SeriesSample& sample) {
      timestamps.push_back(sample.timestamp);
      values.push_back(sample.value);
    });
  }

  row.stats = agent_tools::computeStats(timestamps, values);
  row.resolved = true;
  return row;
}

QTableWidgetItem* makeItem(const QString& text, bool numeric) {
  auto* item = new QTableWidgetItem(text);
  if (numeric) {
    item->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
  }
  return item;
}

QString number(double value) {
  return QString::number(value, 'g', 6);
}

}  // namespace

PlotStatsPanel::PlotStatsPanel(PlotWidget* plot, SessionManager* session, CatalogModel* catalog, QWidget* parent)
    : QWidget(parent), ui_(new Ui::PlotStatsPanel), plot_(plot), session_(session), catalog_(catalog) {
  ui_->setupUi(this);

  ui_->tableStats->setColumnCount(kColumnCount);
  ui_->tableStats->setHorizontalHeaderLabels(
      {tr("Series"), tr("Count"), tr("Min"), tr("Max"), tr("Mean"), tr("Std dev"), tr("Rate (Hz)"), tr("Invalid")});
  ui_->tableStats->verticalHeader()->setVisible(false);
  // Interactive: the user drags the column borders. A refresh rewrites the rows only, so the widths stay.
  QHeaderView* header = ui_->tableStats->horizontalHeader();
  header->setSectionResizeMode(QHeaderView::Interactive);
  header->setStretchLastSection(false);
  header->setDefaultSectionSize(kDefaultColumnWidth);
  header->resizeSection(kName, kNameColumnWidth);

  refresh_timer_.setSingleShot(true);
  connect(&refresh_timer_, &QTimer::timeout, this, &PlotStatsPanel::refresh);

  connect(ui_->radioVisibleRange, &QRadioButton::toggled, this, [this]() { refresh(); });

  if (plot != nullptr) {
    connect(plot, &PlotWidgetBase::curveListChanged, this, [this]() { requestRefresh(kViewChangeDelayMs); });
    connect(plot, &PlotWidget::curveVisibilityChanged, this, [this]() { requestRefresh(kViewChangeDelayMs); });
    // Reads the axis after the delay, not in the slot: the signal can fire before the axis map settles.
    connect(plot, &PlotWidget::visibleXRangeChanged, this, [this]() {
      if (ui_->radioVisibleRange->isChecked()) {
        requestRefresh(kViewChangeDelayMs);
      }
    });
  }
  if (session_ != nullptr) {
    connect(session_, &SessionManager::samplesIngested, this, [this](const QVector<TopicId>& ids, bool) {
      onSamplesIngested(ids);
    });
    connect(session_, qOverload<>(&SessionManager::displayOffsetChanged), this, [this]() {
      requestRefresh(kViewChangeDelayMs);
    });
    connect(session_, qOverload<DatasetId>(&SessionManager::displayOffsetChanged), this, [this](DatasetId) {
      requestRefresh(kViewChangeDelayMs);
    });
  }
}

PlotStatsPanel::~PlotStatsPanel() {
  delete ui_;
}

void PlotStatsPanel::showEvent(QShowEvent* event) {
  QWidget::showEvent(event);
  refresh();
}

void PlotStatsPanel::requestRefresh(int delay_ms) {
  if (refresh_timer_.isActive() && refresh_timer_.remainingTime() <= delay_ms) {
    return;
  }
  refresh_timer_.start(delay_ms);
}

void PlotStatsPanel::onSamplesIngested(const QVector<TopicId>& ids) {
  if (plot_.isNull() || catalog_ == nullptr) {
    return;
  }
  for (const auto& info : plot_->curveList()) {
    const auto descriptor = catalog_->curveDescriptor(info.source_name);
    if (descriptor.has_value() && ids.contains(descriptor->topic_id)) {
      requestRefresh(kIngestDelayMs);
      return;
    }
  }
}

void PlotStatsPanel::refresh() {
  if (plot_.isNull() || session_ == nullptr || catalog_ == nullptr) {
    return;
  }

  const bool whole_series = ui_->radioWholeSeries->isChecked();
  const QRectF view = plot_->currentBoundingRect();
  const double x0 = std::min(view.left(), view.right());
  const double x1 = std::max(view.left(), view.right());

  std::vector<Row> rows;
  for (const auto& info : plot_->curveList()) {
    rows.push_back(readRow(info, *session_, *catalog_, whole_series, x0, x1));
  }

  QTableWidget* table = ui_->tableStats;
  table->setRowCount(static_cast<int>(rows.size()));
  const QString none = QString::fromUtf8("\xE2\x80\x94");
  for (int index = 0; index < static_cast<int>(rows.size()); ++index) {
    const Row& row = rows[static_cast<std::size_t>(index)];
    const agent_tools::SeriesStats& stats = row.stats;

    table->setItem(index, kName, makeItem(row.hidden ? tr("%1 (hidden)").arg(row.name) : row.name, false));

    if (!row.resolved) {
      table->setItem(index, kCount, makeItem(tr("no data"), true));
      for (int column = kMin; column < kColumnCount; ++column) {
        table->setItem(index, column, makeItem(none, true));
      }
      continue;
    }

    table->setItem(index, kCount, makeItem(QString::number(stats.count), true));
    // A series with no finite values, or with no sample in range, has no min/max/mean: a dash, never a fabricated 0.
    table->setItem(index, kMin, makeItem(stats.has_values ? number(stats.min) : none, true));
    table->setItem(index, kMax, makeItem(stats.has_values ? number(stats.max) : none, true));
    table->setItem(index, kMean, makeItem(stats.has_values ? number(stats.mean) : none, true));
    table->setItem(index, kStddev, makeItem(stats.has_values ? number(stats.stddev) : none, true));
    table->setItem(index, kRate, makeItem(stats.rate_hz > 0.0 ? QString::number(stats.rate_hz, 'f', 2) : none, true));
    table->setItem(index, kInvalid, makeItem(QString::number(stats.invalid), true));
  }
}

}  // namespace PJ
