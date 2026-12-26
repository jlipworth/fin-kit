import { useEffect, useRef } from "react";
import {
  createChart, type IChartApi, type ISeriesApi, type LineData, type Time, type WhitespaceData,
} from "lightweight-charts";
import { formatPrice, SeriesFeed, type PricePoint, type SeriesPoint } from "../lib/series";

export type HistoryPoint = PricePoint;

const toLineData = ({ time, value }: SeriesPoint): LineData<Time> => ({ time: time as Time, value });

const toSeriesPoints = (data: LineData<Time> | WhitespaceData<Time>): SeriesPoint[] =>
  "value" in data ? [{ time: data.time as number, value: data.value }] : [];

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
  const feedRef = useRef(new SeriesFeed());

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
      feedRef.current = new SeriesFeed();
    };
  }, []);

  // Add tRPC history whenever some arrives: at first, and after a reconnect.
  // setData() replaces the live points, so the feed merges them in.
  useEffect(() => {
    const series = seriesRef.current;
    if (!series) return;
    const points = feedRef.current.history(history, series.data().flatMap(toSeriesPoints));
    if (points) series.setData(points.map(toLineData));
  }, [history]);

  // Depend on the values: `latest` is a new object on every render, including
  // those caused by other streams.
  const price = latest?.price;
  const timestamp = latest?.timestamp;
  useEffect(() => {
    if (price === undefined || timestamp === undefined || !seriesRef.current) return;
    const point = feedRef.current.live({ price, timestamp });
    if (point) seriesRef.current.update(toLineData(point));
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
