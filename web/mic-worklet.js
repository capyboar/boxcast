/* Microphone PCM tap, served as a real same-origin file (iPadOS Safari can
   hang on audioWorklet.addModule() with a blob: URL). */
class BoxcastMic extends AudioWorkletProcessor {
  process(inputs) {
    const ch = inputs[0] && inputs[0][0];
    if (ch) this.port.postMessage(ch.slice());
    return true;
  }
}
registerProcessor("boxcast-mic", BoxcastMic);
