const report = self.postMessage.bind(self)
self.onunhandledrejection = e => report({ error: String(e.reason?.stack || e.reason) })
try {
    await import('/probe.js')
    report({ ok: true })
} catch (error) {
    report({ error: String(error?.stack || error) })
}
