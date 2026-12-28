/* Microphone PCM tap, served as a real same-origin file (iPadOS Safari can
   hang on audioWorklet.addModule() with a blob: URL).
   Batches the 128-sample render quanta into 960-sample (20 ms at 48 kHz)
   chunks inside the audio thread, so the main thread gets 50 messages per
   second instead of 375 and is far less likely to jitter or drop audio. */
class BoxcastMic extends AudioWorkletProcessor {
  constructor() {
    super();
    this.chunk = new Float32Array(960);
    this.filled = 0;
  }
  process(inputs) {
    const ch = inputs[0] && inputs[0][0];
    if (!ch) return true;
    let off = 0;
    while (off < ch.length) {
      const n = Math.min(this.chunk.length - this.filled, ch.length - off);
      this.chunk.set(ch.subarray(off, off + n), this.filled);
      this.filled += n;
      off += n;
      if (this.filled === this.chunk.length) {
        const out = this.chunk.slice();
        this.port.postMessage(out, [out.buffer]);
        this.filled = 0;
      }
    }
    return true;
  }
}
registerProcessor("boxcast-mic", BoxcastMic);
