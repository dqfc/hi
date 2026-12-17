// Runs before every JavaScript page. It returns the function that starts one.
(function () {
  const { parse, stringify } = JSON;
  const native = $store, load = $load, write = $write, escape = $escape;
  delete globalThis.$store;
  delete globalThis.$load;
  delete globalThis.$write;
  delete globalThis.$escape;

  globalThis.store = {
    get(key, other) {
      const v = native.get(key);
      return v === undefined ? other : parse(v);
    },
    set(key, value) {
      const v = stringify(value);
      if (v === undefined) native.delete(key);
      else native.set(key, v);
    },
    delete(key) { native.delete(key); },
    keys() { return native.keys(); },
  };
  globalThis.write = function (...all) { for (const x of all) write(x); };
  globalThis.console = { log, info: log, warn: log, error: log };
  // Safe inside <script> too, where escapeHtml is not.
  globalThis.json = (x) => {
    const v = stringify(x);
    return v === undefined ? "null" : v.replace(/[<>&\u2028\u2029]/g, (c) => "\\u" + c.charCodeAt(0).toString(16).padStart(4, "0"));
  };

  // These make a huge text in one step, which the time limit cannot stop.
  const most = 10 * 1024 * 1024;
  const { repeat, padStart, padEnd } = String.prototype;
  const limit = (n) => { if (n > most) throw new RangeError("the text would be too long"); };
  const replace = (name, f) => Object.defineProperty(String.prototype, name, { value: f, writable: true, configurable: true });
  replace("repeat", function (n) { limit(String(this).length * n); return repeat.call(this, n); });
  replace("padStart", function (n, s) { limit(n); return padStart.call(this, n, s); });
  replace("padEnd", function (n, s) { limit(n); return padEnd.call(this, n, s); });

  const includeFrom = (dir) => function include(name, data) {
    const found = load(dir, name);
    if (found) found[1].call(undefined, includeFrom(found[0]), data, write, escape);
  };
  return (name) => includeFrom("")("/" + name);
})()
