// Retrom OpenShiina AudioWorklet host (GPL-3.0-or-later).
export async function openAudio(workletURL) {
  const context = new AudioContext();
  const gain = context.createGain();
  try {
    await context.audioWorklet.addModule(workletURL);
    const node = new AudioWorkletNode(context, "openshiina-output", {outputChannelCount: [2]});
    node.connect(gain);
    gain.connect(context.destination);
    const channel = new MessageChannel();
    node.port.postMessage({port: channel.port1}, [channel.port1]);
    return {
      port: channel.port2,
      sampleRate: context.sampleRate,
      resume: () => (context.state === "running" ? Promise.resolve() : context.resume()),
      pause: () => (context.state === "suspended" ? Promise.resolve() : context.suspend()),
      volume: value => {
        gain.gain.value = Math.max(0, Math.min(1, Number.isFinite(value) ? value : 1));
      },
      close: async () => {
        try {
          node.disconnect();
        } catch {}
        try {
          gain.disconnect();
        } catch {}
        try {
          channel.port2.close();
        } catch {}
        await context.close();
      },
    };
  } catch (error) {
    await context.close();
    throw error;
  }
}
