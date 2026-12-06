const rate = 16000;
const frameSamples = rate / 50;

class GravisMic extends AudioWorkletProcessor {
  constructor() {
    super();
    this.credits = 0;
    this.started = false;
    this.samples = 0;
    this.weight = 0;
    this.sum = 0;
    this.frame = new DataView(new ArrayBuffer(frameSamples * 2));
    this.port.onmessage = ({ data }) => {
      if (data === "start") {
        this.started = true;
        this.credits = 4;
      } else if (data === "credit") {
        this.credits += 1;
      }
    };
  }

  process([channels]) {
    if (!this.started || !channels?.length) return true;
    const width = sampleRate / rate;
    for (let index = 0; index < channels[0].length; index++) {
      let input = 0;
      for (const channel of channels) input += channel[index];
      input /= channels.length;
      // Average each output interval, including fractional input samples at 44.1 kHz.
      let left = 1;
      while (left > 1e-9) {
        const weight = Math.min(width - this.weight, left);
        this.weight += weight;
        this.sum += weight * input;
        left -= weight;
        if (this.weight >= width - 1e-9) {
          const value = Math.max(-1, Math.min(1, this.sum / width));
          this.frame.setInt16(this.samples++ * 2, value * (value < 0 ? 32768 : 32767), true);
          this.sum = 0;
          this.weight = 0;
          if (this.samples === frameSamples) {
            this.samples = 0;
            if (this.credits > 0) {
              this.credits -= 1;
              const frame = this.frame.buffer;
              this.port.postMessage({ frame, time: currentTime + index / sampleRate }, [frame]);
              this.frame = new DataView(new ArrayBuffer(frameSamples * 2));
            }
          }
        }
      }
    }
    // The zero-filled worklet output keeps the graph running silently on the device.
    return true;
  }
}

registerProcessor("gravis-mic", GravisMic);
