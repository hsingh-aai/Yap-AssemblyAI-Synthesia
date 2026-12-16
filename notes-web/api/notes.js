// POST /api/notes   the watch saves a note: {"notes": "...", "transcript": "...", "summarized": true, "device": "..."}
// GET  /api/notes   the saved notes as JSON, newest first (dashboard password); ?sig=1 only a change marker

import { randomBytes } from "node:crypto";
import { waitUntil } from "@vercel/functions";
import { askForPassword, enhanceAndSave, personAllowed, recentNotes, saveNote, signature, watchAllowed } from "./_lib.js";

const MAX_BYTES = 32 * 1024;
const clip = (v, n) => (typeof v === "string" ? v.slice(0, n) : "");

export async function POST(request) {
  if (!watchAllowed(request)) return Response.json({ error: "not allowed" }, { status: 401 });
  const raw = await request.text();
  if (raw.length > MAX_BYTES) return Response.json({ error: "too big" }, { status: 413 });
  let body;
  try {
    body = JSON.parse(raw);
  } catch {
    return Response.json({ error: "not JSON" }, { status: 400 });
  }
  const note = {
    created_at: new Date().toISOString(),
    notes: clip(body.notes, 8000),
    transcript: clip(body.transcript, 16000),
    summarized: body.summarized !== false,
    device: clip(body.device, 40),
  };
  if (!note.notes && !note.transcript) return Response.json({ error: "empty note" }, { status: 400 });
  const id = `${note.created_at}-${randomBytes(4).toString("hex")}`;
  await saveNote(id, note);
  waitUntil(enhanceAndSave(id, note));  // the watch gets its answer now; the Granola notes follow in a few seconds
  return Response.json({ id }, { status: 201 });
}

export async function GET(request) {
  if (!personAllowed(request)) return askForPassword();
  const notes = await recentNotes();
  if (new URL(request.url).searchParams.has("sig")) return Response.json({ sig: signature(notes) });
  return Response.json({ notes });
}
