import { createSurface, pixels } from './canvas';
import { FRAME_FORMATS } from './detector-messages';

/** A frame of a video, held until it's released. */
export interface CapturedFrame {
  /** For the detector, which should be given it to keep. */
  image: ImageData | VideoFrame;
  /** For drawing, until the frame is released. */
  picture: HTMLCanvasElement | VideoFrame;
  width: number;
  height: number;
  /** Whether the detector gets the video's own frame, not read by a canvas. */
  direct: boolean;
  release(): void;
}

// TypeScript's DOM types don't include the rotation yet.
type RotatableFrame = VideoFrame & { rotation?: number; flip?: boolean };

/** How long to wait before checking again which way up frames are, in ms. */
const CHECK_INTERVAL = 1000;

/**
 * Captures frames of a video for the detector.
 *
 * Browsers with WebCodecs can give the detector a video's own frames, which is
 * much faster than reading their pixels from a canvas: that converts them to
 * RGB, on this thread, and may fetch them from the GPU. But some cameras'
 * frames need turning upright, which only canvases do.
 */
export function createFrameSource(video: HTMLVideoElement) {
  const free: CanvasRenderingContext2D[] = [];
  let direct = 'VideoFrame' in window;
  /** The kind of frame last found to be upright, if the browser didn't say. */
  let upright = '';
  let nextCheck = 0;

  /** What a frame's rotation can depend on. */
  const kind = () =>
    [video.videoWidth, video.videoHeight, screen.orientation?.angle].join();

  /** The video's own frame, if it's upright and the detector can read it. */
  function ownFrame(): VideoFrame | undefined {
    if (!direct) return;
    let frame: RotatableFrame;
    try {
      frame = new VideoFrame(video);
    } catch {
      return;
    }
    const { format, visibleRect, rotation, flip } = frame;
    if (
      FRAME_FORMATS[format ?? ''] &&
      visibleRect?.width === video.videoWidth &&
      visibleRect.height === video.videoHeight &&
      !rotation &&
      !flip
    ) {
      if (rotation === 0 || upright === kind()) return frame;
      if (performance.now() >= nextCheck) {
        nextCheck = performance.now() + CHECK_INTERVAL;
        check(frame);
        return;
      }
    }
    frame.close();
  }

  /** Finds out whether a frame is the same way up as the video, and closes it. */
  async function check(frame: VideoFrame): Promise<void> {
    const checking = kind();
    const { videoWidth: width, videoHeight: height } = video;
    const bytes = FRAME_FORMATS[frame.format!]!;
    try {
      const { data: rgba } = pixels(video, width, height);
      const data = new Uint8Array(frame.allocationSize());
      const [{ offset, stride }] = await frame.copyTo(data);
      const shown: number[] = [];
      const own: number[] = [];
      for (let row = 0.5; row < 48; row++) {
        for (let column = 0.5; column < 48; column++) {
          const x = Math.floor((column * width) / 48);
          const y = Math.floor((row * height) / 48);
          const i = 4 * (y * width + x);
          shown.push(rgba[i] + rgba[i + 1] + rgba[i + 2]);
          const j = offset + y * stride + x * bytes;
          own.push(bytes === 1 ? data[j] : data[j] + data[j + 1] + data[j + 2]);
        }
      }
      // A plain or symmetrical picture can't tell, so is checked again later.
      const same = correlation(shown, own);
      const turned = correlation(shown, own.reverse());
      if (same > 0.9 && same > turned + 0.1) upright = checking;
    } catch {
      direct = false;
    } finally {
      frame.close();
    }
  }

  return {
    /** Captures the video's current frame. */
    capture(): CapturedFrame {
      const { videoWidth: width, videoHeight: height } = video;
      const frame = ownFrame();
      if (frame) {
        return {
          image: frame.clone(),
          picture: frame,
          width,
          height,
          direct: true,
          release: () => frame.close(),
        };
      }
      const surface = free.pop() ?? createSurface();
      return {
        image: pixels(video, width, height, surface),
        picture: surface.canvas,
        width,
        height,
        direct: false,
        release: () => free.push(surface),
      };
    },

    /** Stops using the video's own frames, if the detector can't read them. */
    avoidDirect() {
      direct = false;
    },
  };
}

/** How alike two series are, from -1 to 1, or 0 if either doesn't vary. */
function correlation(a: number[], b: number[]): number {
  const mean = (values: number[]) =>
    values.reduce((sum, v) => sum + v, 0) / values.length;
  const meanA = mean(a);
  const meanB = mean(b);
  let ab = 0;
  let aa = 0;
  let bb = 0;
  for (let i = 0; i < a.length; i++) {
    ab += (a[i] - meanA) * (b[i] - meanB);
    aa += (a[i] - meanA) ** 2;
    bb += (b[i] - meanB) ** 2;
  }
  return aa && bb ? ab / Math.sqrt(aa * bb) : 0;
}
