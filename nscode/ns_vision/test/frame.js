// Exercise the actual release module after the deterministic device probes.
const report = value => fetch('/result', {method: 'POST', body: JSON.stringify(value)})
window.addEventListener('error', event => report({error: event.message}))
window.addEventListener('unhandledrejection', event => report({error: String(event.reason)}))
requestAnimationFrame(function check() {
    if (document.body.classList.contains('fallback')) return report({error: 'WebGPU fell back'})
    if (!window.vision || !document.querySelector('#loading').hidden) return requestAnimationFrame(check)
    const {errors, runtime} = window.vision
    runtime.device.queue.onSubmittedWorkDone().then(() => report(errors.length ? {error: errors.join(', ')} : {ok: true}))
})
