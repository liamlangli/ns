const DB_NAME = 'liamlangli_space_db';
const DB_VERSION = 1;
const STORE_PAGES = 'pages';
const STORE_META = 'meta';
const PAGE_ORDER = 'pageOrder';

let dbPromise = null;

export function openPagesDB() {
  if (dbPromise) return dbPromise;
  dbPromise = new Promise(resolve => {
    if (typeof indexedDB === 'undefined') {
      resolve(null);
      return;
    }
    try {
      const req = indexedDB.open(DB_NAME, DB_VERSION);
      let blocked = false;
      req.onupgradeneeded = () => {
        const db = req.result;
        if (!db.objectStoreNames.contains(STORE_PAGES)) {
          db.createObjectStore(STORE_PAGES, { keyPath: 'id' });
        }
        if (!db.objectStoreNames.contains(STORE_META)) {
          db.createObjectStore(STORE_META, { keyPath: 'key' });
        }
      };
      req.onsuccess = () => {
        if (blocked) {
          req.result.close();
          return;
        }
        req.result.onversionchange = () => {
          req.result.close();
          dbPromise = null;
        };
        resolve(req.result);
      };
      req.onerror = () => resolve(null);
      req.onblocked = () => {
        blocked = true;
        resolve(null);
      };
    } catch {
      resolve(null);
    }
  });
  dbPromise.then(db => {
    if (!db) dbPromise = null;
  });
  return dbPromise;
}

function idbReq(request) {
  return new Promise((resolve, reject) => {
    request.onsuccess = () => resolve(request.result);
    request.onerror = () => reject(request.error);
  });
}

function validPagesByCreation(pages) {
  return pages
    .filter(p => Number.isInteger(p.id) && p.id > 0)
    .sort((a, b) => (a.createdAt || a.id) - (b.createdAt || b.id));
}

function orderedPageIds(pages, savedOrder) {
  const remaining = new Set(validPagesByCreation(pages).map(page => page.id));
  const ordered = Array.isArray(savedOrder) ? savedOrder.filter(id => remaining.delete(id)) : [];
  return ordered.concat([...remaining]);
}

export async function loadAllPages() {
  const db = await openPagesDB();
  if (!db) return { aboutLayout: null, pages: [], pageOrder: [], demoNscSeeded: false };
  const tx = db.transaction([STORE_PAGES, STORE_META], 'readonly');
  const meta = tx.objectStore(STORE_META);
  const [pages, aboutMeta, orderMeta, seedMeta] = await Promise.all([
    idbReq(tx.objectStore(STORE_PAGES).getAll()),
    idbReq(meta.get('aboutLayout')),
    idbReq(meta.get(PAGE_ORDER)),
    idbReq(meta.get('demoNscSeeded')),
  ]);
  return {
    aboutLayout: aboutMeta?.value || null,
    pages: validPagesByCreation(pages),
    pageOrder: Array.isArray(orderMeta?.value) ? orderMeta.value : [],
    demoNscSeeded: Boolean(seedMeta?.value),
  };
}

export async function markDemoNscSeeded() {
  const db = await writableDB();
  const tx = db.transaction(STORE_META, 'readwrite');
  tx.objectStore(STORE_META).put({ key: 'demoNscSeeded', value: true });
  await transactionDone(tx);
}

function transactionDone(tx) {
  return new Promise((resolve, reject) => {
    tx.oncomplete = resolve;
    tx.onabort = () => reject(tx.error || new Error('Storage transaction aborted'));
  });
}

async function writableDB() {
  const db = await openPagesDB();
  if (!db) throw new Error('Local storage is unavailable');
  return db;
}

export async function insertPageRecord(record, capacity) {
  const db = await writableDB();
  const tx = db.transaction([STORE_PAGES, STORE_META], 'readwrite');
  const store = tx.objectStore(STORE_PAGES);
  const meta = tx.objectStore(STORE_META);
  let saved = null;
  store.getAllKeys().onsuccess = event => {
    const keys = event.target.result;
    if (keys.length >= capacity) return;
    meta.get('nextId').onsuccess = nextEvent => {
      const highest = keys.reduce((max, id) => Math.max(max, id), 0);
      const id = Math.max(highest + 1, Number(nextEvent.target.result?.value) || 1);
      saved = { ...record, id };
      store.add(saved);
      meta.put({ key: 'nextId', value: id + 1 });
    };
  };
  await transactionDone(tx);
  return saved;
}

export async function swapPageOrder(first, second) {
  const db = await writableDB();
  const tx = db.transaction([STORE_PAGES, STORE_META], 'readwrite');
  const store = tx.objectStore(STORE_PAGES);
  const meta = tx.objectStore(STORE_META);
  let order = null;
  store.getAll().onsuccess = ({ target: { result: pages } }) => {
    meta.get(PAGE_ORDER).onsuccess = event => {
      const ids = orderedPageIds(pages, event.target.result?.value);
      const from = ids.indexOf(first);
      const to = ids.indexOf(second);
      if (from < 0 || to < 0 || from === to) return;
      [ids[from], ids[to]] = [ids[to], ids[from]];
      meta.put({ key: PAGE_ORDER, value: ids });
      order = ids;
    };
  };
  await transactionDone(tx);
  return order;
}

export async function deletePageRecord(id) {
  const db = await writableDB();
  const tx = db.transaction([STORE_PAGES, STORE_META], 'readwrite');
  const meta = tx.objectStore(STORE_META);
  tx.objectStore(STORE_PAGES).delete(id);
  meta.get(PAGE_ORDER).onsuccess = event => {
    const order = event.target.result?.value;
    if (Array.isArray(order) && order.includes(id)) {
      meta.put({ key: PAGE_ORDER, value: order.filter(pageId => pageId !== id) });
    }
  };
  await transactionDone(tx);
}

function updateRecord(store, { id, ...changes }) {
  store.get(id).onsuccess = event => {
    const record = event.target.result;
    if (record) store.put({ ...record, ...changes });
  };
}

export async function savePageDetails(id, title, address) {
  const db = await writableDB();
  const tx = db.transaction(STORE_PAGES, 'readwrite');
  const store = tx.objectStore(STORE_PAGES);
  let saved = null;
  store.get(id).onsuccess = event => {
    const record = event.target.result;
    if (!record) return;
    saved = { ...record, title, updatedAt: Date.now() };
    if (address) {
      saved.url = address.url;
      saved.httpFallback = address.httpFallback;
      if (address.url !== record.url) saved.faviconBytes = null;
    }
    store.put(saved);
  };
  await transactionDone(tx);
  return saved;
}

export async function savePageFavicon(id, url, faviconBytes) {
  const db = await writableDB();
  const tx = db.transaction(STORE_PAGES, 'readwrite');
  const store = tx.objectStore(STORE_PAGES);
  store.get(id).onsuccess = event => {
    const record = event.target.result;
    if (record?.url === url) store.put({ ...record, faviconBytes });
  };
  await transactionDone(tx);
}

export async function saveLayoutBatch(aboutLayout, pageLayouts) {
  const db = await writableDB();
  const tx = db.transaction([STORE_PAGES, STORE_META], 'readwrite');
  tx.objectStore(STORE_META).put({ key: 'aboutLayout', value: aboutLayout });
  const store = tx.objectStore(STORE_PAGES);
  for (const layout of pageLayouts) updateRecord(store, layout);
  await transactionDone(tx);
}
