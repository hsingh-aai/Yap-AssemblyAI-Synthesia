// Shared by the notes functions: who may do what, and where notes live.
//
// The watch posts with "authorization: Bearer <NOTES_TOKEN>". People read the dashboard with HTTP Basic auth: any
// user name, password NOTES_PASSWORD. Notes are JSON files in a private Vercel Blob store under notes/.

import { timingSafeEqual } from "node:crypto";
import { get, list, put } from "@vercel/blob";

const same = (a, b) => {
  const x = Buffer.from(a || ""), y = Buffer.from(b || "");
  return x.length > 0 && x.length === y.length && timingSafeEqual(x, y);
};

export function watchAllowed(request) {
  const h = request.headers.get("authorization") || "";
  return h.startsWith("Bearer ") && same(h.slice(7), process.env.NOTES_TOKEN);
}

export function personAllowed(request) {
  const h = request.headers.get("authorization") || "";
  if (!h.startsWith("Basic ")) return false;
  const pass = Buffer.from(h.slice(6), "base64").toString("utf8").split(":").slice(1).join(":");
  return same(pass, process.env.NOTES_PASSWORD);
}

export const askForPassword = () =>
  new Response("Yap notes: sign in with the dashboard password.", {
    status: 401,
    headers: { "www-authenticate": 'Basic realm="Yap notes", charset="UTF-8"' },
  });

export const PREFIX = "notes/";

// Pathnames sort by time: notes/<ISO time>-<random>.json.
export const idOf = (pathname) => pathname.slice(PREFIX.length).replace(/\.json$/, "");
export const validId = (id) => /^[0-9TZ:.\-]+-[a-z0-9]{6,}$/i.test(id || "");

export async function readNote(id) {
  const r = await get(`${PREFIX}${id}.json`, { access: "private", useCache: false });
  if (!r || !r.stream) return null;
  const text = await new Response(r.stream).text();
  return { id, ...JSON.parse(text) };
}

// Newest first, at most `limit`, each read in full (a demo holds tens of notes, not thousands).
export async function recentNotes(limit = 60) {
  const blobs = [];
  let cursor;
  do {
    const page = await list({ prefix: PREFIX, cursor, limit: 1000 });
    blobs.push(...page.blobs);
    cursor = page.hasMore ? page.cursor : undefined;
  } while (cursor);
  blobs.sort((a, b) => (a.pathname < b.pathname ? 1 : -1));
  const notes = await Promise.all(blobs.slice(0, limit).map((b) => readNote(idOf(b.pathname)).catch(() => null)));
  return notes.filter(Boolean);
}

// Granola-style notes, written on the server from the transcript with AssemblyAI's LLM Gateway: a title, a summary,
// key points and action items. The watch's own short summary stays as it was (it's what the watch screen showed).
const LLM_URL = "https://llm-gateway.assemblyai.com/v1/chat/completions";
const PROMPT = `You write meeting notes from a voice note transcript, like Granola.
Return only JSON, no markdown fences, in exactly this shape:
{"title": "3 to 7 word title", "summary": "2 to 3 sentences", "key_points": ["..."], "action_items": [{"task": "...", "owner": "name or empty"}]}
Rules: use only what the speaker said; never invent facts, names, dates or tasks. key_points: 2 to 6 short bullets.
action_items: only tasks someone said should be done; [] if none. Plain text in every string.`;

export async function enhance(note) {
  const said = (note.transcript || note.notes || "").trim();
  const key = process.env.ASSEMBLYAI_API_KEY;
  if (!said || !key) return null;
  const r = await fetch(LLM_URL, {
    method: "POST",
    headers: { authorization: key, "content-type": "application/json" },
    body: JSON.stringify({
      model: process.env.AAI_LLM_MODEL || "gemma-4-31b",
      max_tokens: 900,
      messages: [{ role: "system", content: PROMPT }, { role: "user", content: said }],
    }),
    signal: AbortSignal.timeout(25000),
  });
  if (!r.ok) throw new Error(`LLM Gateway ${r.status}`);
  const text = (await r.json()).choices?.[0]?.message?.content || "";
  const json = JSON.parse(text.slice(text.indexOf("{"), text.lastIndexOf("}") + 1));
  const str = (v, n) => (typeof v === "string" ? v.trim().slice(0, n) : "");
  return {
    title: str(json.title, 80),
    summary: str(json.summary, 800),
    key_points: (Array.isArray(json.key_points) ? json.key_points : []).map((p) => str(p, 240)).filter(Boolean).slice(0, 8),
    action_items: (Array.isArray(json.action_items) ? json.action_items : [])
      .map((a) => (typeof a === "string" ? { task: str(a, 200), owner: "" } : { task: str(a?.task, 200), owner: str(a?.owner, 60) }))
      .filter((a) => a.task)
      .slice(0, 10),
  };
}

export async function saveNote(id, note) {
  const { id: _drop, ...body } = note;
  await put(`${PREFIX}${id}.json`, JSON.stringify(body), {
    access: "private",
    contentType: "application/json",
    addRandomSuffix: false,
    allowOverwrite: true,
  });
}

// Write the Granola notes for one note and store them with it. Errors are kept on the note, not thrown.
export async function enhanceAndSave(id, note) {
  try {
    const enhanced = await enhance(note);
    if (enhanced) await saveNote(id, { ...note, enhanced, enhance_error: undefined });
  } catch (e) {
    await saveNote(id, { ...note, enhance_error: String(e.message || e).slice(0, 120) }).catch(() => {});
  }
}

// Changes when a note arrives or its AI notes finish: the open dashboard polls it and reloads.
export const signature = (notes) => notes.map((n) => `${n.id}:${n.enhanced ? 1 : n.enhance_error ? 2 : 0}`).join(",");
