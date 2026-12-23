import { createSignal, For, onCleanup, onMount } from 'solid-js';
import type { Size } from './canvas';

/** What's timed, in ms, for each frame. */
export type Stage =
  | 'camera'
  | 'read'
  | 'detectorWait'
  | 'detect'
  | 'pageWait'
  | 'drawWait'
  | 'draw'
  | 'delay';
type Rate = 'camera' | 'searched';

interface Reading {
  /** Average times, for the stages that have been timed. */
  times: Partial<Record<Stage, number>>;
  /** Frames per second. */
  rates: Record<Rate, number>;
}

/** Collects measurements to be read as averages at intervals. */
export function createPerfMeter() {
  let samples = new Map<Stage, number[]>();
  let times: Reading['times'] = {};
  let frames = { camera: 0, searched: 0 };
  let since = performance.now();

  function restart() {
    samples = new Map();
    frames = { camera: 0, searched: 0 };
    since = performance.now();
  }

  return {
    time(stage: Stage, ms: number) {
      // Nothing reads or clears these while the stats are hidden.
      const recent = samples.get(stage)?.slice(-99) ?? [];
      samples.set(stage, [...recent, ms]);
    },

    count(rate: Rate, n = 1) {
      frames[rate] += n;
    },

    /** Forgets everything, e.g. when the picture changes. */
    reset() {
      times = {};
      restart();
    },

    /** Averages since the last reading, or older times if there are no new ones. */
    read(): Reading {
      const seconds = (performance.now() - since) / 1000;
      const rates = {
        camera: frames.camera / seconds,
        searched: frames.searched / seconds,
      };
      times = { ...times };
      for (const [stage, ms] of samples) {
        times[stage] = ms.reduce((a, b) => a + b, 0) / ms.length;
      }
      restart();
      return { times, rates };
    },
  };
}

export type PerfMeter = ReturnType<typeof createPerfMeter>;

/** Shows how quickly the app is finding tags, updated every second. */
export function PerfStats(props: {
  meter: PerfMeter;
  size: Size;
  /** Whether the picture is from the camera, rather than still. */
  live: boolean;
  /** Whether outlines are shown with the frame that they're from. */
  matched: boolean;
  /** Whether the detector gets the camera's frames without a canvas. */
  direct: boolean;
  /** Whether the detector uses SIMD, once it has loaded. */
  simd?: boolean;
}) {
  const [reading, setReading] = createSignal<Reading>();
  onMount(() => {
    props.meter.reset();
    const timer = setInterval(() => setReading(props.meter.read()), 1000);
    onCleanup(() => clearInterval(timer));
  });

  const time = (stage: Stage) => {
    const ms = reading()?.times[stage];
    return ms === undefined ? '–' : `${ms.toFixed(1)} ms`;
  };
  const rate = (name: Rate) => {
    const fps = reading()?.rates[name];
    return fps === undefined ? '–' : `${fps.toFixed(0)} fps`;
  };
  const rows = (): [string, string][] => {
    const size = `${props.size.width}×${props.size.height}`;
    const detector: [string, string] = [
      'Detector',
      props.simd === undefined ? '–' : props.simd ? 'SIMD' : 'No SIMD',
    ];
    if (!props.live) {
      return [['Picture', size], ['Find tags', time('detect')], detector];
    }
    return [
      ['Camera', size],
      ['Camera rate', rate('camera')],
      ['Detection rate', rate('searched')],
      ['Camera delay', time('camera')],
      ['Read frame', time('read')],
      ['Detector wait', time('detectorWait')],
      ['Find tags', time('detect')],
      ['Page wait', time('pageWait')],
      ['Draw wait', time('drawWait')],
      ['Draw', time('draw')],
      ['App delay', time('delay')],
      ['Outlines', props.matched ? 'In sync' : 'Lagging'],
      ['Frames', props.direct ? 'Direct' : 'Via canvas'],
      detector,
    ];
  };

  return (
    <section class="perf-stats" aria-label="Performance stats">
      <dl>
        <For each={rows()}>
          {([name, value]) => (
            <div>
              <dt>{name}</dt>
              <dd>{value}</dd>
            </div>
          )}
        </For>
      </dl>
    </section>
  );
}
