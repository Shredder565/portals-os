// Dimensions Sponsor Skipper. Independent code; segment times come from the
// public SponsorBlock API (https://sponsor.ajay.app), data CC BY-NC-SA 4.0.
(() => {
  "use strict";

  // Add e.g. "selfpromo", "interaction", "intro", "outro" to skip more.
  const CATEGORIES = ["sponsor"];
  const API = "https://sponsor.ajay.app/api/skipSegments/";

  let videoId = null;
  let segments = [];
  let video = null;

  function currentVideoId() {
    const u = new URL(location.href);
    if (u.pathname === "/watch") return u.searchParams.get("v");
    const m = u.pathname.match(/^\/(?:embed|shorts|live)\/([\w-]{11})/);
    return m ? m[1] : null;
  }

  async function sha256Hex(text) {
    const buf = await crypto.subtle.digest("SHA-256", new TextEncoder().encode(text));
    return Array.from(new Uint8Array(buf), b => b.toString(16).padStart(2, "0")).join("");
  }

  async function loadSegments(id) {
    // Only the first 4 characters of the hash are sent, so the server
    // cannot tell which video is being watched.
    const prefix = (await sha256Hex(id)).slice(0, 4);
    const url = API + prefix + "?categories=" + encodeURIComponent(JSON.stringify(CATEGORIES));
    const res = await fetch(url, { credentials: "omit" });
    if (!res.ok) return; // 404 means nothing is known for this prefix
    const list = await res.json();
    if (id !== videoId) return; // the user moved on while we waited
    const entry = list.find(v => v.videoID === id);
    segments = entry
      ? entry.segments.filter(s => s.actionType === "skip").map(s => s.segment)
      : [];
  }

  function adPlaying() {
    return !!document.querySelector(".html5-video-player.ad-showing");
  }

  function onTimeUpdate() {
    if (!segments.length || adPlaying()) return;
    const t = video.currentTime;
    for (const [start, end] of segments) {
      if (t >= start && t < end - 0.3) {
        video.currentTime = end;
        toast("Skipped sponsor");
        break;
      }
    }
  }

  function toast(text) {
    const el = document.createElement("div");
    el.textContent = text;
    el.style.cssText =
      "position:fixed;right:24px;bottom:96px;z-index:2147483647;padding:8px 14px;" +
      "background:rgba(20,20,20,.9);color:#fff;font:13px/1.3 Segoe UI,Arial,sans-serif;" +
      "border-radius:6px;pointer-events:none";
    document.documentElement.appendChild(el);
    setTimeout(() => el.remove(), 2500);
  }

  // YouTube changes pages without reloading, so poll for a new video.
  function tick() {
    const id = currentVideoId();
    if (id !== videoId) {
      videoId = id;
      segments = [];
      if (id) loadSegments(id).catch(() => {});
    }
    const v = document.querySelector("video");
    if (v !== video) {
      if (video) video.removeEventListener("timeupdate", onTimeUpdate);
      video = v;
      if (v) v.addEventListener("timeupdate", onTimeUpdate);
    }
  }

  setInterval(tick, 1000);
  tick();
})();
