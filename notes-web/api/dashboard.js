// The dashboard, laid out like Granola: notes down the left grouped by day, the open note on the right with its
// AI notes (title, summary, key points, action items) and the full transcript.
//   GET /         the newest note open        GET /n/<id>   that note open
// Behind the dashboard password (HTTP Basic auth). Notes without AI notes yet get them written in the background.

import { waitUntil } from "@vercel/functions";
import { askForPassword, enhanceAndSave, personAllowed, recentNotes, signature, validId } from "./_lib.js";

const esc = (s) =>
  String(s ?? "").replace(/[&<>"']/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" })[c]);

// The watch's own notes: a summary line, then "To do:" and "- " tasks (or the fallback transcript).
function watchParts(note) {
  const lines = (note.notes || "").split("\n").map((l) => l.trim()).filter(Boolean);
  if (!note.summarized) return { summary: "", todo: [] };
  const at = lines.findIndex((l) => /^to do:/i.test(l));
  const head = at < 0 ? lines : lines.slice(0, at);
  const todo = at < 0 ? [] : lines.slice(at + 1).filter((l) => l.startsWith("-")).map((l) => l.replace(/^-\s*/, ""));
  return { summary: head.join(" "), todo };
}

function view(note) {
  const e = note.enhanced;
  const w = watchParts(note);
  const said = note.transcript || "";
  const words = said ? said.split(/\s+/).filter(Boolean).length : 0;
  return {
    title: e?.title || w.summary.split(/[.!?]/)[0].slice(0, 60) || said.slice(0, 50) || "Untitled note",
    summary: e?.summary || w.summary,
    points: e?.key_points || [],
    actions: e?.action_items || w.todo.map((t) => ({ task: t, owner: "" })),
    said,
    words,
    pending: !e && !note.enhance_error && !!said && !!process.env.ASSEMBLYAI_API_KEY,
    error: note.enhance_error,
  };
}

const dayOf = (iso) => iso.slice(0, 10);

const page = (title, side, main, count) => `<!DOCTYPE html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>${esc(title)}</title>
<style>
  :root { --bg:#FBFAF7; --side:#F3F1EB; --line:#E4E0D5; --text:#1C1B16; --muted:#6F6A58; --quiet:#9A9482;
          --accent:#887BDD; --accent-soft:#ECE9FA; --ok:#4E8A5B; }
  * { box-sizing: border-box; }
  html, body { height: 100%; }
  body { margin:0; background:var(--bg); color:var(--text); font:15px/1.55 ui-sans-serif, -apple-system, system-ui, sans-serif;
         display:grid; grid-template-columns: 300px 1fr; }
  aside { background:var(--side); border-right:1px solid var(--line); height:100vh; position:sticky; top:0; overflow:auto; padding:18px 12px; }
  .brand { display:flex; align-items:center; gap:10px; padding:4px 8px 14px; }
  .face { width:30px; height:30px; border-radius:50%; background:#1C1B16; border:2px solid var(--accent);
          display:flex; align-items:center; justify-content:center; gap:3px; flex:none; }
  .face i { width:7px; height:10px; border-radius:50%; background:var(--accent); display:block; }
  .brand b { font: 600 17px/1 ui-serif, Georgia, serif; }
  .brand span { color:var(--quiet); font-size:12px; margin-left:auto; }
  input[type=search] { width:100%; border:1px solid var(--line); background:#fff; border-radius:8px; padding:8px 10px;
                       font:inherit; font-size:14px; margin-bottom:10px; outline:none; }
  input[type=search]:focus { border-color:var(--accent); }
  .day { color:var(--quiet); font-size:12px; font-weight:600; padding:14px 8px 4px; }
  a.item { display:block; text-decoration:none; color:inherit; padding:8px 10px; border-radius:8px; }
  a.item:hover { background:#EAE7DE; }
  a.item.on { background:#fff; box-shadow:0 0 0 1px var(--line); }
  a.item .t { font-weight:550; font-size:14px; white-space:nowrap; overflow:hidden; text-overflow:ellipsis; }
  a.item .m { color:var(--quiet); font-size:12px; }
  main { padding:48px 56px 96px; max-width: 860px; width:100%; }
  .meta { display:flex; flex-wrap:wrap; gap:8px; color:var(--muted); font-size:13px; margin-bottom:10px; }
  .chip { background:var(--side); border:1px solid var(--line); border-radius:99px; padding:1px 10px; }
  .chip.live { background:var(--accent-soft); border-color:transparent; color:#5A4DB5; }
  h1 { font: 600 32px/1.2 ui-serif, Georgia, serif; margin: 0 0 18px; letter-spacing:-.01em; }
  .tabs { display:flex; gap:4px; border-bottom:1px solid var(--line); margin: 8px 0 22px; }
  .tabs button { font:inherit; font-size:14px; background:none; border:0; padding:8px 12px; color:var(--muted); cursor:pointer;
                 border-bottom:2px solid transparent; margin-bottom:-1px; }
  .tabs button.on { color:var(--text); border-color:var(--accent); font-weight:550; }
  .pane { display:none; } .pane.on { display:block; }
  h2 { font-size:13px; font-weight:650; color:var(--muted); text-transform:uppercase; letter-spacing:.06em; margin:26px 0 8px; }
  p.summary { font-size:17px; line-height:1.6; margin:0; }
  ul.points { margin:0; padding-left:20px; } ul.points li { margin:4px 0; }
  ul.todo { list-style:none; padding:0; margin:0; }
  ul.todo li { display:flex; gap:10px; align-items:flex-start; padding:6px 0; }
  ul.todo input { margin-top:5px; accent-color: var(--accent); width:16px; height:16px; }
  ul.todo li.done span { text-decoration:line-through; color:var(--quiet); }
  .owner { color:var(--accent); font-size:13px; margin-left:6px; }
  .none, .note { color:var(--quiet); }
  .said { white-space:pre-wrap; line-height:1.7; font-size:15.5px; }
  .empty { margin-top:12vh; text-align:center; color:var(--muted); }
  .empty .face { width:64px; height:64px; margin:0 auto 18px; border-width:3px; gap:6px; }
  .empty .face i { width:15px; height:21px; }
  @media (max-width: 760px) { body { grid-template-columns: 1fr; } aside { position:static; height:auto; max-height:40vh; } main { padding:28px 20px 60px; } }
</style></head>
<body>
<aside>
  <div class="brand"><div class="face"><i></i><i></i></div><b>Notetaker</b><span>${count} note${count === 1 ? "" : "s"}</span></div>
  <input type="search" placeholder="Search notes" oninput="filter(this.value)">
  ${side}
</aside>
<main>${main}</main>
<script>
  const fmt = (d, o) => d.toLocaleString([], o);
  const today = new Date().toDateString(), yest = new Date(Date.now() - 864e5).toDateString();
  for (const el of document.querySelectorAll("[data-day]")) {
    const d = new Date(el.dataset.day + "T12:00:00Z");
    el.textContent = d.toDateString() === today ? "Today" : d.toDateString() === yest ? "Yesterday" : fmt(d, { weekday: "long", month: "short", day: "numeric" });
  }
  for (const el of document.querySelectorAll("time[data-t]")) el.textContent = fmt(new Date(el.dateTime), { hour: "numeric", minute: "2-digit" });
  for (const el of document.querySelectorAll("time[data-full]")) el.textContent = fmt(new Date(el.dateTime), { weekday: "short", month: "short", day: "numeric", hour: "numeric", minute: "2-digit" });
  function filter(q) {
    q = q.toLowerCase();
    for (const a of document.querySelectorAll("a.item")) a.style.display = a.dataset.s.includes(q) ? "" : "none";
  }
  function tab(name) {
    for (const b of document.querySelectorAll(".tabs button")) b.classList.toggle("on", b.dataset.p === name);
    for (const p of document.querySelectorAll(".pane")) p.classList.toggle("on", p.id === name);
  }
  // Action items tick off on this device.
  for (const box of document.querySelectorAll("ul.todo input")) {
    const k = "yap-done:" + box.dataset.k;
    box.checked = localStorage.getItem(k) === "1";
    box.parentElement.classList.toggle("done", box.checked);
    box.onchange = () => { localStorage.setItem(k, box.checked ? "1" : "0"); box.parentElement.classList.toggle("done", box.checked); };
  }
  // New notes, or AI notes finishing, show up without a manual refresh.
  const sig = ${JSON.stringify("__SIG__")};
  setInterval(async () => {
    try {
      const r = await fetch("/api/notes?sig=1", { cache: "no-store" });
      if (r.ok && (await r.json()).sig !== sig) location.reload();
    } catch {}
  }, 8000);
</script></body></html>`;

function sidebar(notes, openId) {
  let out = "", day = "";
  for (const n of notes) {
    const v = view(n);
    if (dayOf(n.created_at) !== day) {
      day = dayOf(n.created_at);
      out += `<div class="day" data-day="${day}">${day}</div>`;
    }
    const search = `${v.title} ${v.summary} ${v.said}`.toLowerCase();
    out += `<a class="item${n.id === openId ? " on" : ""}" href="/n/${encodeURIComponent(n.id)}" data-s="${esc(search)}">
      <div class="t">${esc(v.title)}</div>
      <div class="m"><time data-t datetime="${esc(n.created_at)}"></time>${v.actions.length ? ` · ${v.actions.length} to do` : ""}</div></a>`;
  }
  return out;
}

function notePane(n) {
  const v = view(n);
  const status = v.pending
    ? '<span class="chip live">Writing notes…</span>'
    : v.error
      ? '<span class="chip">Watch summary (AI notes failed)</span>'
      : "";
  const notes = `
    ${v.summary ? `<h2>Summary</h2><p class="summary">${esc(v.summary)}</p>` : ""}
    ${v.points.length ? `<h2>Key points</h2><ul class="points">${v.points.map((p) => `<li>${esc(p)}</li>`).join("")}</ul>` : ""}
    <h2>Action items</h2>
    ${v.actions.length
      ? `<ul class="todo">${v.actions.map((a, i) => `<li><input type="checkbox" data-k="${esc(n.id)}:${i}"><span>${esc(a.task)}${a.owner ? `<span class="owner">${esc(a.owner)}</span>` : ""}</span></li>`).join("")}</ul>`
      : '<p class="none">None.</p>'}
    ${!n.summarized ? '<p class="note">The watch couldn\'t summarize this one; the transcript is in full.</p>' : ""}`;
  return `
    <div class="meta"><time data-full datetime="${esc(n.created_at)}"></time>${v.words ? `<span class="chip">${v.words} words</span>` : ""}${n.device ? `<span class="chip">${esc(n.device)}</span>` : ""}${status}</div>
    <h1>${esc(v.title)}</h1>
    <div class="tabs"><button class="on" data-p="notes" onclick="tab('notes')">Notes</button><button data-p="transcript" onclick="tab('transcript')">Transcript</button></div>
    <section class="pane on" id="notes">${notes}</section>
    <section class="pane" id="transcript">${v.said ? `<div class="said">${esc(v.said)}</div>` : '<p class="none">No transcript.</p>'}</section>`;
}

const html = (s, status = 200) =>
  new Response(s, { status, headers: { "content-type": "text/html; charset=utf-8", "cache-control": "no-store" } });

export async function GET(request) {
  if (!personAllowed(request)) return askForPassword();
  const id = new URL(request.url).searchParams.get("id");
  const notes = await recentNotes();
  // Older notes (or ones whose AI notes never ran) get them now, in the background.
  for (const n of notes.filter((n) => !n.enhanced && !n.enhance_error && n.transcript).slice(0, 3))
    waitUntil(enhanceAndSave(n.id, n));
  const open = id ? (validId(id) ? notes.find((n) => n.id === id) : null) : notes[0];
  const main = open
    ? notePane(open)
    : notes.length
      ? '<div class="empty">That note isn\'t here.</div>'
      : '<div class="empty"><div class="face"><i></i><i></i></div>No notes yet.<br>On the watch: Notetaker, press yellow, talk, press yellow.</div>';
  const title = open ? `${view(open).title} · Notetaker` : "Notetaker";
  return html(page(title, sidebar(notes, open?.id), main, notes.length).replace('"__SIG__"', JSON.stringify(signature(notes))), open || !id ? 200 : 404);
}
