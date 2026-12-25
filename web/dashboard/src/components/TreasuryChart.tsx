import { useEffect, useRef } from "react";
import { createChart, type IChartApi, type ISeriesApi, type LineData, type Time } from "lightweight-charts";
import {
  bufferLivePoint,
  formatPrice,
  mergeSeries,
  toSeriesPoint,
  type PricePoint,
  type SeriesPoint,
} from "../lib/series";

export type HistoryPoint = PricePoint;

/** Live points (one per second) kept while history is loading. */
const MAX_BUFFERED_POINTS = 10_000;

const toLineData = ({ time, value }: SeriesPoint): LineData<Time> => ({ time: time as Time, value });

interface TreasuryChartProps {
  latest: PricePoint | undefined;
  history?: HistoryPoint[];
  /** The history request has finished, successfully or not. */
  historySettled: boolean;
  label: string;
  dimmed?: boolean;
}

export function TreasuryChart({ latest, history, historySettled, label, dimmed }: TreasuryChartProps) {
  const containerRef = useRef<HTMLDivElement>(null);
  const chartRef = useRef<IChartApi | null>(null);
  const seriesRef = useRef<ISeriesApi<"Line"> | null>(null);
  const lastTimeRef = useRef<number>(0);
  const historyDoneRef = useRef(false);
  const liveBufferRef = useRef<SeriesPoint[]>([]);

  useEffect(() => {
    if (!containerRef.current) return;

    const chart = createChart(containerRef.current, {
      width: containerRef.current.clientWidth,
      height: 250,
      layout: {
        background: { color: "#1a1a2e" },
        textColor: "#e0e0e0",
      },
      grid: {
        vertLines: { color: "#2a2a3e" },
        horzLines: { color: "#2a2a3e" },
      },
      timeScale: { timeVisible: true, secondsVisible: true },
    });

    const series = chart.addLineSeries({
      color: "#4fc3f7",
      lineWidth: 2,
    });

    chartRef.current = chart;
    seriesRef.current = series;

    const onResize = () => {
      if (containerRef.current) {
        chart.applyOptions({ width: containerRef.current.clientWidth });
      }
    };
    window.addEventListener("resize", onResize);

    return () => {
      window.removeEventListener("resize", onResize);
      chart.remove();
      // A remounted effect starts from an empty chart.
      chartRef.current = null;
      seriesRef.current = null;
      lastTimeRef.current = 0;
      historyDoneRef.current = false;
      liveBufferRef.current = [];
    };
  }, []);

  // Seed the series once from tRPC history. Live points usually arrive first;
  // setData() replaces them, so merge in the ones received so far. If there is
  // no history the chart stays live-only and the buffer is no longer needed.
  useEffect(() => {
    if (!historySettled || historyDoneRef.current || !seriesRef.current) return;
    const points = history ? mergeSeries(history, liveBufferRef.current) : [];
    if (points.length > 0) {
      seriesRef.current.setData(points.map(toLineData));
      lastTimeRef.current = points[points.length - 1].time;
    }
    historyDoneRef.current = true;
    liveBufferRef.current = [];
  }, [history, historySettled]);

  // Depend on the values: `latest` is a new object on every render, including
  // those caused by other streams.
  const price = latest?.price;
  const timestamp = latest?.timestamp;
  useEffect(() => {
    if (price === undefined || timestamp === undefined || !seriesRef.current) return;
    const point = toSeriesPoint({ price, timestamp });
    // series.update() throws on out-of-order times; skip stale points.
    if (!point || point.time < lastTimeRef.current) return;
    seriesRef.current.update(toLineData(point));
    lastTimeRef.current = point.time;

    if (!historyDoneRef.current) {
      bufferLivePoint(liveBufferRef.current, point, MAX_BUFFERED_POINTS);
    }
  }, [price, timestamp]);

  const priceText = price === undefined ? null : formatPrice(price);

  return (
    <div className={`chart-panel${dimmed ? " dimmed" : ""}`}>
      <div className="chart-header">
        <span className="chart-label">{label}</span>
        {priceText !== null && <span className="chart-price">{priceText}</span>}
      </div>
      <div className="chart-container" ref={containerRef} />
    </div>
  );
}
