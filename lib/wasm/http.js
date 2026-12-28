// Same handle contract as http.ns. Keep response text on the browser side
// until the caller asks for it, and abort the fetch when a handle is released.
Object.assign(NSBrowserRuntime.prototype, {
  http(name, a) {
    const requests = this.httpRequests ||= new Map();
    if (name === "http_fetch_start") {
      const method = this.readString(a[0]) || "GET";
      const url = this.readString(a[1]);
      const headers = new Headers();
      for (const line of this.readString(a[2]).split("\n")) {
        const i = line.indexOf(":");
        if (i > 0) {
          try { headers.set(line.slice(0, i).trim(), line.slice(i + 1).trim()); }
          catch { return 0; }
        }
      }
      const body = this.readString(a[3]);
      const id = this.nextHandle++;
      const controller = new AbortController();
      const record = {status: 0, text: "", controller};
      requests.set(id, record);
      if (a[4] > 0) record.timer = setTimeout(() => controller.abort(), a[4]);
      fetch(url, {method, headers, body: body || undefined, cache: "no-store", signal: controller.signal})
        .then(async response => {
          record.text = await response.text();
          record.status = response.status;
        })
        .catch(() => { record.status = -1; })
        .finally(() => clearTimeout(record.timer));
      return id;
    }
    const record = requests.get(a[0]);
    if (name === "http_fetch_status") return record?.status ?? -2;
    if (name === "http_fetch_body") return this.writeString(record?.text ?? "");
    if (name === "http_fetch_release") {
      if (!record) return;
      requests.delete(a[0]);
      clearTimeout(record.timer);
      if (!record.status) record.controller.abort();
      return;
    }
    throw new Error("Unsupported browser HTTP import " + name);
  },
});
