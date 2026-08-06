import { useState, useEffect, useRef, useCallback } from "react";

// ─── ROSBRIDGE CONFIG ────────────────────────────────────────────────────────
const ROS_URL = `ws://${window.location.hostname}:9090`;

const TOPICS = {
  STOP_REQUEST: "/delivery/stop_request",   // String  (station name)  UI → node
  START:        "/delivery/start",          // Empty                   UI → node
  CONTINUE:     "/delivery/continue",       // Empty                   UI → node
  FLUSH_FUTURE: "/delivery/flush_future",   // Empty                   UI → node
  STATUS:       "/delivery/status",         // String (latched, JSON)  node → UI
  ROUTES:       "/delivery/available_routes",// String (latched, JSON) node → UI
  ROSOUT:       "/rosout",
};

// ─── STATES (mirror aruco_station_detector.State) ────────────────────────────
const S = {
  IDLE:       "IDLE",
  DIR_CHECK:  "DIR_CHECK",
  WAITING:    "WAITING",
  OUTBOUND:   "OUTBOUND",
  ARRIVED:    "ARRIVED",
  RETURNING:  "RETURNING",
  CONFIRMING: "CONFIRMING",
};

// ─── ROS HOOK ─────────────────────────────────────────────────────────────────
function useROS() {
  const wsRef       = useRef(null);
  const subMap      = useRef({});   // topic -> [cb, ...]
  const subMeta     = useRef({});   // topic -> { type, latch }
  const [connected, setConnected] = useState(false);
  const reconnTimer = useRef(null);

  const send = useCallback((obj) => {
    if (wsRef.current?.readyState === WebSocket.OPEN)
      wsRef.current.send(JSON.stringify(obj));
  }, []);

  const _sub = useCallback((topic, type, cb, latch) => {
    if (!subMap.current[topic]) subMap.current[topic] = [];
    subMap.current[topic].push(cb);
    subMeta.current[topic] = { type, latch: !!latch };
    send(
      latch
        ? { op: "subscribe", topic, type, queue_length: 1, latch: true }
        : { op: "subscribe", topic, type }
    );
    return () => {
      subMap.current[topic] = (subMap.current[topic] || []).filter((f) => f !== cb);
    };
  }, [send]);

  const subscribe        = useCallback((t, ty, cb) => _sub(t, ty, cb, false), [_sub]);
  const subscribeLatched = useCallback((t, ty, cb) => _sub(t, ty, cb, true),  [_sub]);

  const publish = useCallback((topic, type, msg) => {
    send({ op: "publish", topic, msg, type });
  }, [send]);

  const connect = useCallback(() => {
    if (wsRef.current) wsRef.current.close();
    const ws = new WebSocket(ROS_URL);
    wsRef.current = ws;
    ws.onopen = () => {
      setConnected(true);
      clearTimeout(reconnTimer.current);
      // Re-subscribe with the correct type + latch flags after a reconnect.
      Object.entries(subMeta.current).forEach(([topic, meta]) =>
        send(
          meta.latch
            ? { op: "subscribe", topic, type: meta.type, queue_length: 1, latch: true }
            : { op: "subscribe", topic, type: meta.type }
        )
      );
      console.info("[ROSBridge] Connected →", ROS_URL);
    };
    ws.onmessage = (e) => {
      try {
        const pkt = JSON.parse(e.data);
        if (pkt.op === "publish" && subMap.current[pkt.topic])
          subMap.current[pkt.topic].forEach((cb) => cb(pkt.msg));
      } catch (_) {}
    };
    ws.onclose = () => {
      setConnected(false);
      console.warn("[ROSBridge] Disconnected — reconnecting in 1s…");
      reconnTimer.current = setTimeout(connect, 1000);
    };
    ws.onerror = (e) => console.error("[ROSBridge] Error", e);
  }, [send]);

  useEffect(() => {
    connect();
    return () => { clearTimeout(reconnTimer.current); wsRef.current?.close(); };
  }, []); // eslint-disable-line

  return { connected, subscribe, subscribeLatched, publish };
}

// ─── HELPERS ─────────────────────────────────────────────────────────────────
const pretty = (name) => (name || "").replace(/_/g, " ");

const isMoving = (s) =>
  s === S.OUTBOUND || s === S.RETURNING || s === S.WAITING || s === S.DIR_CHECK;

const tripActive = (s) => s !== S.IDLE;

// per-state visual language
const stateColor = {
  [S.IDLE]:       "text-gray-400",
  [S.DIR_CHECK]:  "text-violet-400",
  [S.WAITING]:    "text-amber-400",
  [S.OUTBOUND]:   "text-emerald-400",
  [S.ARRIVED]:    "text-red-400",
  [S.RETURNING]:  "text-sky-400",
  [S.CONFIRMING]: "text-orange-400",
};
const stateDot = {
  [S.IDLE]:       "bg-gray-500",
  [S.DIR_CHECK]:  "bg-violet-400",
  [S.WAITING]:    "bg-amber-400",
  [S.OUTBOUND]:   "bg-emerald-400",
  [S.ARRIVED]:    "bg-red-500",
  [S.RETURNING]:  "bg-sky-400",
  [S.CONFIRMING]: "bg-orange-400",
};

// Big-hero contextual label. Target text only advances when the node advances
// `target`, which it does only after /delivery/continue.
const heroLabel = (state, phase) => {
  switch (state) {
    case S.IDLE:       return "Awaiting dispatch";
    case S.DIR_CHECK:  return "Checking direction";
    case S.WAITING:    return phase === "RETURNING" ? "Next stop" : "Departing to";
    case S.OUTBOUND:   return "En route to";
    case S.ARRIVED:    return "Arrived at";
    case S.RETURNING:  return "Next stop";
    case S.CONFIRMING: return "Confirming arrival";
    default:           return "";
  }
};

// ─── CONNECTION PILL ──────────────────────────────────────────────────────────
const ConnPill = ({ connected }) => (
  <div className={`flex items-center gap-2 px-3 py-1.5 rounded-full border text-xs tracking-widest uppercase
    ${connected
      ? "border-emerald-500/40 bg-emerald-500/10 text-emerald-400"
      : "border-red-500/40 bg-red-500/10 text-red-400"}`}>
    <span className={`w-1.5 h-1.5 rounded-full ${connected ? "bg-emerald-400 animate-pulse" : "bg-red-500"}`} />
    {connected ? "LINKED" : "OFFLINE"}
  </div>
);

// ─── HERO — current destination in large text ─────────────────────────────────
const Hero = ({ state, phase, target, map, connected, currentTrip, serviced }) => {
  const moving   = isMoving(state);
  // During DIR_CHECK the node hasn't set target yet — show the intended max.
  const shownRaw = target && target.length ? target : (state === S.DIR_CHECK ? currentTrip[0] : "");
  const station  = shownRaw ? pretty(shownRaw) : "—";
  const label    = heroLabel(state, phase);
  const remaining = currentTrip.length;

  return (
    <div className={`rounded-2xl border overflow-hidden
      ${state === S.ARRIVED ? "border-red-500/50" : "border-white/8"}`}
      style={{
        backdropFilter: "blur(16px)",
        background: "rgba(0,0,0,0.45)",
        animation: state === S.ARRIVED ? "arrived-pulse 1.5s ease-in-out infinite alternate" : "none",
      }}>
      <div className="flex flex-col md:flex-row">

        {/* LEFT — the destination, dominant */}
        <div className="flex-1 px-6 py-6 min-w-0">
          <div className="flex items-center gap-2 mb-1">
            <span className={`w-2 h-2 rounded-full ${stateDot[state]} ${moving ? "animate-pulse" : ""}`} />
            <p className={`text-[11px] tracking-[0.35em] uppercase ${stateColor[state]}`}
              style={{ fontFamily: "'DM Mono', monospace" }}>
              {label}
            </p>
          </div>
          <p className="text-5xl md:text-6xl font-bold uppercase leading-[0.95] tracking-wide text-white truncate"
            style={{ fontFamily: "'Teko', sans-serif" }}>
            {station}
          </p>
          {tripActive(state) && (
            <p className="text-[10px] text-gray-500 tracking-widest uppercase mt-2"
              style={{ fontFamily: "'DM Mono', monospace" }}>
              {serviced.length} serviced · {remaining} remaining this trip
            </p>
          )}
        </div>

        {/* RIGHT — state + phase + map + link, pushed to the side */}
        <div className="flex md:flex-col items-end justify-between gap-3 px-6 py-5 border-t md:border-t-0 md:border-l border-white/8 bg-white/[0.015]">
          <div className="flex flex-col items-end gap-1.5">
            <p className={`text-2xl font-bold tracking-widest uppercase leading-none ${stateColor[state]}`}
              style={{ fontFamily: "'Teko', sans-serif" }}>{state}</p>
            {phase && phase !== "IDLE" && (
              <span className="text-[9px] bg-white/5 border border-white/8 px-2 py-0.5 rounded-full text-gray-400 tracking-widest uppercase"
                style={{ fontFamily: "'DM Mono', monospace" }}>
                {phase.replace(/_/g, " ")}
              </span>
            )}
            {map && map !== "unknown" && (
              <span className="text-[9px] text-gray-600 tracking-widest uppercase"
                style={{ fontFamily: "'DM Mono', monospace" }}>map · {map}</span>
            )}
          </div>
          <ConnPill connected={connected} />
        </div>
      </div>
    </div>
  );
};

// ─── ADD-STOP DROPDOWN + CONFIRM ──────────────────────────────────────────────
const AddStop = ({ stations, queued, disabled, onConfirm }) => {
  const [open,    setOpen]    = useState(false);
  const [pending, setPending] = useState(null); // raw station name awaiting confirm
  const ref = useRef(null);

  useEffect(() => {
    const onDoc = (e) => { if (ref.current && !ref.current.contains(e.target)) { setOpen(false); setPending(null); } };
    document.addEventListener("mousedown", onDoc);
    return () => document.removeEventListener("mousedown", onDoc);
  }, []);

  const commit = () => { onConfirm(pending); setPending(null); setOpen(false); };

  return (
    <div className="relative" ref={ref}>
      <button
        onClick={() => { if (!disabled) { setOpen((v) => !v); setPending(null); } }}
        disabled={disabled}
        className={`w-full flex items-center justify-center gap-2 rounded-xl border py-3.5 font-bold tracking-widest uppercase transition-all duration-200
          ${disabled
            ? "border-white/5 bg-white/[0.02] text-gray-700 cursor-not-allowed"
            : "border-red-500/60 bg-red-500/10 text-white hover:bg-red-500/20 hover:border-red-500 cursor-pointer active:scale-[0.99]"}`}
        style={{ fontFamily: "'Teko', sans-serif" }}>
        <svg viewBox="0 0 16 16" fill="none" className={`w-4 h-4 ${disabled ? "text-gray-700" : "text-red-400"}`}>
          <path d="M8 3v10M3 8h10" stroke="currentColor" strokeWidth="1.6" strokeLinecap="round" />
        </svg>
        <span className="text-lg leading-none">Request Stop</span>
        <svg viewBox="0 0 10 10" fill="none"
          className={`w-3 h-3 text-gray-400 transition-transform ${open ? "rotate-180" : ""}`}>
          <path d="M2 4l3 3 3-3" stroke="currentColor" strokeWidth="1.3" strokeLinecap="round" />
        </svg>
      </button>

      {open && (
        <div className="absolute z-40 top-0 left-full ml-2 w-96 rounded-xl border border-white/10 overflow-hidden shadow-2xl"
          style={{ background: "rgba(8,8,8,0.98)", backdropFilter: "blur(12px)" }}>

          {/* confirm bar */}
          {pending ? (
            <div className="p-4 flex flex-col gap-3">
              <p className="text-[11px] text-gray-400 tracking-wide"
                style={{ fontFamily: "'DM Mono', monospace" }}>
                Add <span className="text-white font-semibold">{pretty(pending)}</span> to the trip?
              </p>
              <div className="grid grid-cols-2 gap-2">
                <button onClick={() => setPending(null)}
                  className="rounded-lg border border-white/10 bg-white/5 py-2 text-[11px] tracking-widest uppercase text-gray-400 hover:text-white hover:bg-white/10 transition-all"
                  style={{ fontFamily: "'DM Mono', monospace" }}>Cancel</button>
                <button onClick={commit}
                  className="rounded-lg border border-red-500 bg-red-500/20 py-2 text-[11px] tracking-widest uppercase text-white hover:bg-red-500/30 transition-all"
                  style={{ fontFamily: "'DM Mono', monospace" }}>Confirm</button>
              </div>
            </div>
          ) : (
            <div className="grid grid-cols-2 gap-1.5 p-2 max-h-[70vh] overflow-y-auto overscroll-contain"
              style={{ scrollbarWidth: "thin", scrollbarColor: "#374151 transparent" }}>
              {stations.length === 0 ? (
                <p className="col-span-2 px-2 py-3 text-[10px] text-gray-600 tracking-widest uppercase">No stations available</p>
              ) : (
                stations.map((raw) => {
                  const already = queued.has(raw);
                  return (
                    <button key={raw}
                      disabled={already}
                      onClick={() => !already && setPending(raw)}
                      className={`text-left px-3 py-2.5 rounded-lg border transition-colors
                        ${already
                          ? "opacity-40 cursor-not-allowed border-white/5 bg-white/[0.02]"
                          : "border-white/8 bg-white/[0.03] hover:bg-red-500/10 hover:border-red-500/40 cursor-pointer"}`}>
                      <span className="block text-base tracking-wide uppercase text-gray-200 truncate leading-none"
                        style={{ fontFamily: "'Teko', sans-serif" }}>{pretty(raw)}</span>
                      {already && (
                        <span className="block text-[8px] tracking-widest uppercase text-gray-500 mt-1"
                          style={{ fontFamily: "'DM Mono', monospace" }}>queued</span>
                      )}
                    </button>
                  );
                })
              )}
            </div>
          )}
        </div>
      )}
    </div>
  );
};

// ─── COMMAND BUTTONS (Start / Continue) ───────────────────────────────────────
const CommandButtons = ({ state, tripCount, onStart, onContinue }) => {
  const canStart    = state === S.IDLE && tripCount > 0;
  const canContinue = state === S.ARRIVED;
  const base = "relative overflow-hidden flex flex-col items-center justify-center gap-1.5 rounded-2xl border font-bold tracking-widest uppercase transition-all duration-200 w-full py-6";

  return (
    <div className="grid grid-cols-2 gap-3">
      {/* START */}
      <button onClick={onStart} disabled={!canStart}
        className={`${base} ${canStart
          ? "border-red-500 bg-red-500/10 text-white hover:bg-red-500/20 hover:scale-[1.02] hover:shadow-xl hover:shadow-red-500/25 cursor-pointer active:scale-[0.98]"
          : "border-white/5 bg-white/[0.02] text-gray-700 cursor-not-allowed"}`}
        style={{ fontFamily: "'Teko', sans-serif" }}>
        <svg viewBox="0 0 24 24" fill="none" className={`w-8 h-8 ${canStart ? "text-red-400" : "text-gray-700"}`}>
          <path d="M6 4l14 8-14 8V4z" stroke="currentColor" strokeWidth="1.5" strokeLinejoin="round" />
        </svg>
        <span className="text-xl leading-none">Start Trip</span>
        <span className="text-[9px] font-normal"
          style={{ fontFamily: "'DM Mono', monospace", color: canStart ? "#9ca3af" : "#374151" }}>
          {canStart ? `${tripCount} stop${tripCount > 1 ? "s" : ""} queued` : "queue stops first"}
        </span>
        {canStart && <span className="absolute top-3 right-3 w-1.5 h-1.5 rounded-full bg-red-500 animate-pulse" />}
      </button>

      {/* CONTINUE */}
      <button onClick={onContinue} disabled={!canContinue}
        className={`${base} ${canContinue
          ? "border-emerald-500 bg-emerald-500/10 text-white hover:bg-emerald-500/20 hover:scale-[1.02] hover:shadow-xl hover:shadow-emerald-500/25 cursor-pointer active:scale-[0.98]"
          : "border-white/5 bg-white/[0.02] text-gray-700 cursor-not-allowed"}`}
        style={{ fontFamily: "'Teko', sans-serif" }}>
        <svg viewBox="0 0 24 24" fill="none" className={`w-8 h-8 ${canContinue ? "text-emerald-400" : "text-gray-700"}`}>
          <path d="M5 12h12M13 6l6 6-6 6" stroke="currentColor" strokeWidth="1.6" strokeLinecap="round" strokeLinejoin="round" />
        </svg>
        <span className="text-xl leading-none">Continue</span>
        <span className="text-[9px] font-normal"
          style={{ fontFamily: "'DM Mono', monospace", color: canContinue ? "#9ca3af" : "#374151" }}>
          {canContinue ? "unloaded — proceed" : "awaiting arrival"}
        </span>
        {canContinue && <span className="absolute top-3 right-3 w-1.5 h-1.5 rounded-full bg-emerald-400 animate-pulse" />}
      </button>
    </div>
  );
};

// ─── TRIP PLAN (service sequence + future) ────────────────────────────────────
const TripRow = ({ name, kind }) => {
  // kind: "serviced" | "target" | "queued" | "future"
  const cfg = {
    serviced: { dot: "bg-emerald-500", text: "text-gray-500 line-through", tag: "done",     tagCls: "text-emerald-400 border-emerald-500/30" },
    target:   { dot: "bg-red-500 animate-pulse", text: "text-white",       tag: "en route",  tagCls: "text-red-400 border-red-500/40" },
    queued:   { dot: "bg-sky-500/70", text: "text-gray-300",               tag: "queued",    tagCls: "text-sky-400 border-sky-500/30" },
    future:   { dot: "bg-gray-600",   text: "text-gray-500",               tag: "next trip", tagCls: "text-gray-500 border-white/10" },
  }[kind];
  return (
    <div className="flex items-center gap-3 px-3 py-2 rounded-lg border border-white/[0.04] bg-white/[0.02]">
      <span className={`w-2 h-2 rounded-full flex-shrink-0 ${cfg.dot}`} />
      <span className={`flex-1 text-sm tracking-wide uppercase truncate ${cfg.text}`}
        style={{ fontFamily: "'Teko', sans-serif" }}>{pretty(name)}</span>
      <span className={`text-[8px] tracking-widest uppercase border rounded-full px-2 py-0.5 ${cfg.tagCls}`}
        style={{ fontFamily: "'DM Mono', monospace" }}>{cfg.tag}</span>
    </div>
  );
};

const TripPlan = ({ currentTrip, futureTrip, serviced, target, onFlush }) => {
  const empty = currentTrip.length === 0 && futureTrip.length === 0 && serviced.length === 0;
  return (
    <div className="rounded-2xl border border-white/6 flex flex-col"
      style={{ backdropFilter: "blur(16px)", background: "rgba(0,0,0,0.45)" }}>
      <div className="px-5 pt-5 pb-4 border-b border-white/5 flex items-center justify-between">
        <div className="flex items-center gap-2">
          <div className="w-0.5 h-5 bg-red-500 rounded-full" />
          <p className="text-lg font-semibold tracking-widest uppercase text-white"
            style={{ fontFamily: "'Teko', sans-serif" }}>Trip Plan</p>
        </div>
        {futureTrip.length > 0 && (
          <button onClick={onFlush}
            className="text-[9px] tracking-widest text-gray-600 hover:text-red-400 uppercase transition-colors border border-white/8 px-2.5 py-1 rounded-lg"
            style={{ fontFamily: "'DM Mono', monospace" }}>Flush future</button>
        )}
      </div>

      <div className="p-3 flex flex-col gap-2 overflow-y-auto" style={{ maxHeight: "320px", scrollbarWidth: "none" }}>
        {empty ? (
          <div className="flex flex-col items-center justify-center gap-3 py-10">
            <div className="w-10 h-10 rounded-full border border-white/8 bg-white/5 flex items-center justify-center">
              <svg viewBox="0 0 20 20" fill="none" className="w-5 h-5 text-gray-600">
                <path d="M4 15L10 5l6 10" stroke="currentColor" strokeWidth="1.5" strokeLinecap="round" strokeLinejoin="round" />
                <circle cx="10" cy="15" r="1.5" fill="currentColor" />
              </svg>
            </div>
            <p className="text-[10px] text-gray-600 tracking-widest uppercase text-center">
              No stops queued — request one to begin
            </p>
          </div>
        ) : (
          <>
            {serviced.map((n) => <TripRow key={`s-${n}`} name={n} kind="serviced" />)}
            {currentTrip.map((n) => (
              <TripRow key={`c-${n}`} name={n} kind={n === target ? "target" : "queued"} />
            ))}
            {futureTrip.length > 0 && (
              <>
                <p className="text-[9px] text-gray-600 tracking-[0.3em] uppercase px-1 pt-2"
                  style={{ fontFamily: "'DM Mono', monospace" }}>— next trip —</p>
                {futureTrip.map((n) => <TripRow key={`f-${n}`} name={n} kind="future" />)}
              </>
            )}
          </>
        )}
      </div>
    </div>
  );
};

// ─── LOG ROW / MODAL ──────────────────────────────────────────────────────────
const LogRow = ({ entry }) => {
  const levelColor = { INFO: "text-gray-400", WARN: "text-amber-400", ERROR: "text-red-400", DEBUG: "text-gray-600", FATAL: "text-red-300" };
  return (
    <div className="flex gap-2 text-[10px] leading-relaxed border-b border-white/[0.03] pb-1.5"
      style={{ fontFamily: "'DM Mono', monospace" }}>
      <span className="text-gray-700 flex-shrink-0">{entry.time}</span>
      {entry.level && (
        <span className={`flex-shrink-0 w-10 font-medium ${levelColor[entry.level] || "text-gray-500"}`}>{entry.level}</span>
      )}
      <span className="text-gray-400 break-all">{entry.msg}</span>
    </div>
  );
};

const LogModal = ({ log, onClose, onClear }) => {
  const ref = useRef(null);
  useEffect(() => { if (ref.current) ref.current.scrollTop = ref.current.scrollHeight; }, [log]);
  return (
    <div className="fixed inset-0 z-50 flex items-center justify-center p-4"
      style={{ background: "rgba(0,0,0,0.88)", backdropFilter: "blur(10px)" }}>
      <div className="w-full max-w-3xl h-[82vh] rounded-2xl border border-white/10 overflow-hidden flex flex-col"
        style={{ background: "rgba(5,5,5,0.96)" }}>
        <div className="flex items-center justify-between px-6 py-4 border-b border-white/8">
          <div>
            <p className="text-lg font-semibold tracking-widest uppercase text-white"
              style={{ fontFamily: "'Teko', sans-serif" }}>Event Log — Full View</p>
            <p className="text-[9px] text-gray-600 tracking-widest mt-0.5"
              style={{ fontFamily: "'DM Mono', monospace" }}>{log.length} entries · all ROS + system events</p>
          </div>
          <div className="flex items-center gap-3">
            <button onClick={onClear}
              className="text-[10px] tracking-widest text-gray-600 hover:text-red-400 uppercase transition-colors border border-white/8 px-3 py-1.5 rounded-lg"
              style={{ fontFamily: "'DM Mono', monospace" }}>Clear</button>
            <button onClick={onClose}
              className="w-8 h-8 rounded-lg border border-white/8 bg-white/5 hover:bg-white/10 flex items-center justify-center text-gray-400 hover:text-white transition-all">
              <svg viewBox="0 0 14 14" fill="none" className="w-4 h-4">
                <path d="M3 3l8 8M11 3l-8 8" stroke="currentColor" strokeWidth="1.4" strokeLinecap="round" />
              </svg>
            </button>
          </div>
        </div>
        <div ref={ref} className="flex-1 overflow-y-auto p-5 flex flex-col gap-2"
          style={{ scrollbarWidth: "thin", scrollbarColor: "#374151 transparent" }}>
          {log.length === 0
            ? <p className="text-gray-700 text-[10px] tracking-widest uppercase m-auto">No events recorded</p>
            : [...log].reverse().map((e, i) => <LogRow key={i} entry={e} />)}
        </div>
      </div>
    </div>
  );
};

// ─── MAIN PAGE ────────────────────────────────────────────────────────────────
export default function TrovMissionControl() {
  const { connected, subscribe, subscribeLatched, publish } = useROS();

  const [state,        setState]        = useState(S.IDLE);
  const [phase,        setPhase]        = useState("IDLE");
  const [target,       setTarget]       = useState("");
  const [route,        setRoute]        = useState("");
  const [currentTrip,  setCurrentTrip]  = useState([]);
  const [futureTrip,   setFutureTrip]   = useState([]);
  const [serviced,     setServiced]     = useState([]);
  const [activeMap,    setActiveMap]    = useState(null);
  const [stations,     setStations]     = useState([]);   // selectable station names (routes)
  const [log,          setLog]          = useState([]);
  const [logOpen,      setLogOpen]      = useState(false);
  const [logFullscreen,setLogFullscreen]= useState(false);
  const logRef = useRef(null);

  const pushLog = useCallback((msg, level = "INFO") => {
    const time = new Date().toTimeString().slice(0, 8);
    setLog((prev) => [...prev.slice(-150), { time, msg, level }]);
  }, []);

  useEffect(() => {
    if (logRef.current && logOpen) logRef.current.scrollTop = logRef.current.scrollHeight;
  }, [log, logOpen]);

  // ── ROS subscriptions ──────────────────────────────────────────────────────
  useEffect(() => {
    const unsubs = [];

    unsubs.push(subscribeLatched(TOPICS.STATUS, "std_msgs/String", (msg) => {
      const raw = msg.data || "";
      try {
        const p = JSON.parse(raw);
        if (p.state)                    setState(p.state);
        if (p.phase !== undefined)      setPhase(p.phase);
        if (p.target !== undefined)     setTarget(p.target);
        if (p.route !== undefined)      setRoute(p.route);
        if (p.map)                      setActiveMap(p.map);
        if (Array.isArray(p.current_trip)) setCurrentTrip(p.current_trip);
        if (Array.isArray(p.future_trip))  setFutureTrip(p.future_trip);
        if (Array.isArray(p.serviced))     setServiced(p.serviced);
      } catch (e) {
        pushLog(`Malformed status payload: ${raw}`, "WARN");
      }
    }));

    unsubs.push(subscribeLatched(TOPICS.ROUTES, "std_msgs/String", (msg) => {
      const raw = msg.data || "";
      let list = [];
      try {
        const parsed = JSON.parse(raw);
        list = Array.isArray(parsed) ? parsed : (parsed.routes || []);
        if (parsed && parsed.map) setActiveMap(parsed.map);
      } catch {
        list = raw.split(",").map((r) => r.trim()).filter(Boolean);
      }
      setStations(list);
      pushLog(`Stations available: [${list.map(pretty).join(", ")}]`);
    }));

    unsubs.push(subscribe(TOPICS.ROSOUT, "rcl_interfaces/msg/Log", (msg) => {
      const lm = { 10: "DEBUG", 20: "INFO", 30: "WARN", 40: "ERROR", 50: "FATAL" };
      const level = lm[msg.level] || "INFO";
      pushLog(`[${msg.name}] ${msg.msg}`, level);
    }));

    return () => unsubs.forEach((u) => u());
  }, [subscribe, subscribeLatched, pushLog]);

  useEffect(() => {
    pushLog(
      connected ? `ROSBridge connected — ${ROS_URL}` : "ROSBridge disconnected — reconnecting…",
      connected ? "INFO" : "WARN"
    );
  }, [connected, pushLog]);

  // ── command handlers ────────────────────────────────────────────────────────
  const requestStop = (name) => {
    if (!name) return;
    publish(TOPICS.STOP_REQUEST, "std_msgs/String", { data: name });
    pushLog(`Requested stop → "${pretty(name)}"`);
  };
  const handleStart = () => {
    if (state !== S.IDLE || currentTrip.length === 0) return;
    publish(TOPICS.START, "std_msgs/Empty", {});
    pushLog("Sent → /delivery/start");
  };
  const handleContinue = () => {
    if (state !== S.ARRIVED) return;
    publish(TOPICS.CONTINUE, "std_msgs/Empty", {});
    pushLog("Sent → /delivery/continue");
  };
  const handleFlush = () => {
    publish(TOPICS.FLUSH_FUTURE, "std_msgs/Empty", {});
    pushLog("Sent → /delivery/flush_future");
  };

  // stations already committed somewhere → not selectable (node would dedupe)
  const queued = new Set([...currentTrip, ...futureTrip, ...serviced]);

  return (
    <>
      <style>{`
        @import url('https://fonts.googleapis.com/css2?family=Teko:wght@400;500;600;700&family=DM+Mono:wght@300;400;500&display=swap');
        @keyframes arrived-pulse {
          from { box-shadow: 0 0 0px rgba(239,68,68,0); }
          to   { box-shadow: 0 0 24px rgba(239,68,68,0.18); }
        }
        @keyframes fadein {
          from { opacity: 0; transform: translateY(10px); }
          to   { opacity: 1; transform: translateY(0); }
        }
        .fadein { animation: fadein 0.4s ease forwards; }
      `}</style>

      {logFullscreen && (
        <LogModal log={log} onClose={() => setLogFullscreen(false)} onClear={() => setLog([])} />
      )}

      <div className="relative z-0 min-h-screen flex flex-col text-white"
        style={{ fontFamily: "'DM Mono', monospace" }}>

        {/* background */}
        <div className="absolute inset-0 pointer-events-none">
          <img src="/trov.png" alt="" className="w-full h-full object-cover object-center"
            style={{ filter: "brightness(0.35) saturate(0.6)" }} />
          <div className="absolute inset-0"
            style={{ background: "linear-gradient(135deg,rgba(10,0,0,0.82) 0%,rgba(80,10,10,0.55) 50%,rgba(10,0,0,0.90) 100%)" }} />
          <div className="absolute inset-0"
            style={{ background: "radial-gradient(ellipse at 50% 40%,transparent 30%,rgba(0,0,0,0.75) 100%)" }} />
          <div className="absolute inset-0 opacity-[0.04]"
            style={{ backgroundImage: "repeating-linear-gradient(0deg,transparent,transparent 2px,rgba(255,255,255,1) 2px,rgba(255,255,255,1) 3px)" }} />
        </div>

        <main className="flex-1 flex items-start justify-center px-4 py-6">
          <div className="w-full max-w-4xl flex flex-col gap-4 fadein">

            {/* HERO */}
            <Hero
              state={state} phase={phase} target={target} map={activeMap}
              connected={connected} currentTrip={currentTrip} serviced={serviced}
            />

            {/* two-column: commands + trip plan */}
            <div className="grid grid-cols-1 md:grid-cols-2 gap-4">

              {/* LEFT — commands */}
              <div className="relative z-30 rounded-2xl border border-white/6 flex flex-col"
                style={{ backdropFilter: "blur(16px)", background: "rgba(0,0,0,0.45)" }}>
                <div className="px-5 pt-5 pb-4 border-b border-white/5">
                  <div className="flex items-center gap-2 mb-1.5">
                    <div className="w-0.5 h-5 bg-red-500 rounded-full" />
                    <p className="text-lg font-semibold tracking-widest uppercase text-white"
                      style={{ fontFamily: "'Teko', sans-serif" }}>Mission Commands</p>
                  </div>
                  <p className="text-[10px] text-gray-500 leading-relaxed tracking-wide">
                    Queue delivery stops, then start the multi-stop trip. Confirm each unload with Continue — the rover advances to the next stop automatically.
                  </p>
                </div>
                <div className="flex-1 p-4 flex flex-col gap-3">
                  <AddStop
                    stations={stations}
                    queued={queued}
                    disabled={!connected}
                    onConfirm={requestStop}
                  />
                  <CommandButtons
                    state={state}
                    tripCount={currentTrip.length}
                    onStart={handleStart}
                    onContinue={handleContinue}
                  />
                </div>
              </div>

              {/* RIGHT — trip plan */}
              <TripPlan
                currentTrip={currentTrip}
                futureTrip={futureTrip}
                serviced={serviced}
                target={target}
                onFlush={handleFlush}
              />
            </div>

            {/* EVENT LOG */}
            <div className="rounded-2xl border border-white/6 overflow-hidden"
              style={{ backdropFilter: "blur(12px)", background: "rgba(0,0,0,0.50)" }}>
              <div className="flex items-center justify-between px-5 py-3">
                <button onClick={() => setLogOpen((v) => !v)} className="flex items-center gap-2.5 group">
                  <div className="w-5 h-5 rounded-md border border-white/10 bg-white/5 flex items-center justify-center transition-all group-hover:border-red-500/40 group-hover:bg-red-500/5">
                    <svg viewBox="0 0 10 10" fill="none"
                      className={`w-2.5 h-2.5 text-gray-400 transition-transform duration-200 ${logOpen ? "rotate-180" : ""}`}>
                      <path d="M2 4l3 3 3-3" stroke="currentColor" strokeWidth="1.2" strokeLinecap="round" />
                    </svg>
                  </div>
                  <p className="text-[10px] tracking-[0.25em] text-gray-500 uppercase group-hover:text-gray-300 transition-colors">Event Log</p>
                  {log.length > 0 && (
                    <span className="text-[9px] bg-red-500/15 border border-red-500/20 text-red-400 px-2 py-0.5 rounded-full tabular-nums"
                      style={{ fontFamily: "'DM Mono', monospace" }}>{log.length}</span>
                  )}
                </button>
                <div className="flex items-center gap-2">
                  <button onClick={() => { setLogFullscreen(true); setLogOpen(true); }} title="Open fullscreen"
                    className="w-7 h-7 rounded-lg border border-white/8 bg-white/5 hover:bg-white/10 hover:border-white/15 flex items-center justify-center text-gray-500 hover:text-white transition-all">
                    <svg viewBox="0 0 14 14" fill="none" className="w-3.5 h-3.5">
                      <path d="M1 5V2h3M10 2h3v3M13 9v3h-3M4 12H1V9" stroke="currentColor" strokeWidth="1.2" strokeLinecap="round" strokeLinejoin="round" />
                    </svg>
                  </button>
                  {logOpen && (
                    <button onClick={() => setLog([])}
                      className="text-[9px] tracking-widest text-gray-700 hover:text-red-400 uppercase transition-colors"
                      style={{ fontFamily: "'DM Mono', monospace" }}>Clear</button>
                  )}
                </div>
              </div>

              {logOpen && (
                <div className="border-t border-white/5">
                  <div ref={logRef} className="h-48 overflow-y-auto p-4 flex flex-col gap-2"
                    style={{ scrollbarWidth: "thin", scrollbarColor: "#374151 transparent" }}>
                    {log.length === 0
                      ? <p className="text-gray-700 text-[10px] tracking-widest uppercase m-auto">No events yet</p>
                      : [...log].reverse().map((e, i) => <LogRow key={i} entry={e} />)}
                  </div>
                </div>
              )}
            </div>

          </div>
        </main>
      </div>
    </>
  );
}