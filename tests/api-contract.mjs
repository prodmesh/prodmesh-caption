import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { once } from 'node:events';
const child = spawn(process.argv[2], [], { stdio: ['ignore', 'pipe', 'inherit'] });
let ws;
const deadline = setTimeout(() => { child.kill(); throw Error('API contract timeout'); }, 12000);
try {
  const [chunk] = await once(child.stdout, 'data');
  const port = Number(chunk.toString().trim());
  assert.ok(port > 0);
  const status = await fetch(`http://127.0.0.1:${port}/api/status`).then(r=>r.json());
  assert.equal(status.backend, 'null');
  const frames = [];
  ws = new WebSocket(`ws://127.0.0.1:${port}/api/stream`);
  ws.addEventListener('message', e => frames.push(JSON.parse(e.data)));
  await once(ws, 'open');
  const waitFor = async predicate => {
    for (let n=0;n<150;n++) {
      const result = predicate(); if (result) return result;
      await new Promise(r=>setTimeout(r,20));
    }
    throw Error('expected frame missing');
  };
  await waitFor(()=>frames.find(f=>f.type==='state' && f.detail==='capture only'));
  ws.send(JSON.stringify({type:'subscribe',channels:[1],events:['final'],id:'filter'}));
  await waitFor(()=>frames.find(f=>f.ref==='filter'));
  frames.length=0;
  await waitFor(()=>frames.some(f=>f.type==='final'));
  assert.ok(frames.some(f=>f.type==='tick'), 'finals-only gets heartbeat');
  assert.ok(frames.some(f=>f.type==='channels'), 'finals-only gets roster');
  assert.ok(!frames.some(f=>f.type==='partial' || (f.type==='final' && f.ch!==1)));
  ws.send(JSON.stringify({type:'replay',since_seq:0,id:'replay'}));
  await waitFor(()=>frames.some(f=>f.type==='replay_end'));
  const begin = frames.findIndex(f=>f.type==='replay_begin');
  const end = frames.findIndex((f,i)=>i>begin && f.type==='replay_end');
  const replay = frames.slice(begin+1,end);
  assert.ok(replay.length>0);
  assert.equal(frames[begin].count,replay.length);
  assert.ok(replay.every(f=>f.type==='final' && f.ch===1), 'replay honors subscription');
  console.log('PASS actual HTTP/WebSocket: status, state-on-join, filtered heartbeat/roster, replay');
} finally { clearTimeout(deadline); ws?.close(); child.kill(); }
