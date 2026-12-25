import { useEffect, useRef } from "react";
import { createChart, type IChartApi, type ISeriesApi, type LineData, type Time } from "lightweight-charts";
import { mergeSeries, toSeriesPoint, type PricePoint, type SeriesPoint } from "../lib/series";

export type HistoryPoint = PricePoint;

/** Live points kept while waiting for history, which may never arrive. */
const MAX_BUFFERED_POINTS = 10_000;

const toLineData = ({ time, value }: SeriesPoint): LineData<Time> => ({ time: time as Time, value });

interface TreasuryChartProps {
  latest: PricePoint | undefined;
  history?: HistoryPoint[];
  label: string;
  dimmed?: boolean;
}

export function TreasuryChart({ latest, history, label, dimmed }: TreasuryChartProps) {
  const containerRef = useRef<HTMLDivElement>(null);
  const chartRef = useRef<IChartApi | null>(null);
  const seriesRef = useRef<ISeriesApi<"Line"> | null>(null);
  const lastTimeRef = useRef<number>(0);
  const historySeededRef = useRef(false);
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
      historySeededRef.current = false;
      liveBufferRef.current = [];
    };
  }, []);

  // Seed the series once from tRPC history. Live points usually arrive first;
  // setData() replaces them, so merge in the ones received so far.
  useEffect(() => {
    if (!history || historySeededRef.current || !seriesRef.current) return;
    const points = mergeSeries(history, liveBufferRef.current);
    if (points.length > 0) {
      seriesRef.current.setData(points.map(toLineData));
      lastTimeRef.current = points[points.length - 1].time;
    }
    historySeededRef.current = true;
    liveBufferRef.current = [];
  }, [history]);

  useEffect(() => {
    if (!latest || !seriesRef.current) return;
    const point = toSeriesPoint(latest);
    // series.update() throws on out-of-order times; skip stale points.
    if (!point || point.time < lastTimeRef.current) return;
    seriesRef.current.update(toLineData(point));
    lastTimeRef.current = point.time;

    if (!historySeededRef.current) {
      const buffer = liveBufferRef.current;
      buffer.push(point);
      if (buffer.length > MAX_BUFFERED_POINTS) buffer.shift();
    }
  }, [latest]);

  return (
    <div className={`chart-panel${dimmed ? " dimmed" : ""}`}>
      <div className="chart-header">
        <span className="chart-label">{label}</span>
        {latest && (
          <span className="chart-price">{parseFloat(latest.price).toFixed(4)}</span>
        )}
      </div>
      <div className="chart-container" ref={containerRef} />
    </div>
  );
}
