// On screen touch controls for the mobile web build. They pose as a standard mapping gamepad: the page
// replaces navigator.getGamepads() before the engine starts, SDL finds the pad at init and the game reads
// it through its gamepad path (Source/Gameplay/Gameplay.c, Source/Platform.c), so no engine code knows touch.
//
// standard mapping: buttons 0 A, 4 LB, 5 RB, 6 LT, 9 Start, 12..15 d-pad up down left right, 16 Guide
//                   axes 0,1 left stick, 2,3 right stick
(function () {
  const pad = {
    id: 'CEngine touch controls',
    index: 0,
    connected: true,
    mapping: 'standard',
    timestamp: performance.now(),
    axes: [0, 0, 0, 0],
    buttons: Array.from({ length: 17 }, () => ({ pressed: false, touched: false, value: 0 })),
  };
  const Touch = () => { pad.timestamp = performance.now(); };
  const SetButton = (index, down) => {
    const b = pad.buttons[index];
    b.pressed = b.touched = down;
    b.value = down ? 1 : 0;
    Touch();
  };
  const realGetGamepads = navigator.getGamepads ? navigator.getGamepads.bind(navigator) : null;
  navigator.getGamepads = () => {
    const real = realGetGamepads ? Array.from(realGetGamepads()).filter(Boolean) : [];
    return real.length ? real : [pad]; // a real controller wins
  };

  const style = document.createElement('style');
  style.textContent = `
    html, body, canvas { touch-action: none; overscroll-behavior: none; }
    .tc { position: fixed; z-index: 10; touch-action: none; user-select: none; -webkit-user-select: none; }
    .tc-stick { left: 24px; bottom: 24px; width: 150px; height: 150px; border-radius: 50%;
                background: rgba(255,255,255,0.08); border: 2px solid rgba(255,255,255,0.25); }
    .tc-knob { position: absolute; left: 50px; top: 50px; width: 50px; height: 50px; border-radius: 50%;
               background: rgba(255,255,255,0.35); pointer-events: none; }
    .tc-look { right: 0; top: 0; width: 55vw; height: 100vh; }
    .tc-btn { width: 64px; height: 64px; border-radius: 50%; display: flex; align-items: center; justify-content: center;
              font: bold 13px sans-serif; color: #fff; background: rgba(20,20,24,0.55); border: 2px solid rgba(255,255,255,0.35); }
    .tc-btn.down { background: rgba(240,180,76,0.6); }
    .tc-small { width: 48px; height: 48px; font-size: 18px; }
    .tc-top { width: auto; height: 36px; padding: 0 14px; border-radius: 18px; font-size: 13px; }
  `;
  document.head.appendChild(style);

  // the look area sits under the buttons, the stick and buttons get their own touches first
  const look = document.createElement('div');
  look.className = 'tc tc-look';
  document.body.appendChild(look);

  const stick = document.createElement('div');
  stick.className = 'tc tc-stick';
  const knob = document.createElement('div');
  knob.className = 'tc-knob';
  stick.appendChild(knob);
  document.body.appendChild(stick);

  let stickPointer = null;
  const StickMove = (e) => {
    const r = stick.getBoundingClientRect();
    let x = (e.clientX - (r.left + r.width / 2)) / (r.width / 2);
    let y = (e.clientY - (r.top + r.height / 2)) / (r.height / 2);
    const len = Math.hypot(x, y);
    if (len > 1) { x /= len; y /= len; }
    pad.axes[0] = x;
    pad.axes[1] = y;
    knob.style.transform = `translate(${x * 50}px, ${y * 50}px)`;
    Touch();
  };
  const StickEnd = () => {
    stickPointer = null;
    pad.axes[0] = pad.axes[1] = 0;
    knob.style.transform = '';
    Touch();
  };
  stick.addEventListener('pointerdown', (e) => { stickPointer = e.pointerId; stick.setPointerCapture(e.pointerId); StickMove(e); });
  stick.addEventListener('pointermove', (e) => { if (e.pointerId === stickPointer) StickMove(e); });
  stick.addEventListener('pointerup', StickEnd);
  stick.addEventListener('pointercancel', StickEnd);

  // dragging turns the camera: the drag of a frame becomes a right stick deflection for that frame
  let lookPointer = null, lastX = 0, lastY = 0, dragX = 0, dragY = 0;
  look.addEventListener('pointerdown', (e) => { lookPointer = e.pointerId; lastX = e.clientX; lastY = e.clientY; look.setPointerCapture(e.pointerId); });
  look.addEventListener('pointermove', (e) => {
    if (e.pointerId !== lookPointer) return;
    dragX += e.clientX - lastX; dragY += e.clientY - lastY;
    lastX = e.clientX; lastY = e.clientY;
  });
  const LookEnd = () => { lookPointer = null; };
  look.addEventListener('pointerup', LookEnd);
  look.addEventListener('pointercancel', LookEnd);
  (function LookFrame() {
    const x = Math.max(-1, Math.min(1, dragX / 12)), y = Math.max(-1, Math.min(1, dragY / 12));
    if (x !== pad.axes[2] || y !== pad.axes[3]) { pad.axes[2] = x; pad.axes[3] = y; Touch(); }
    dragX = dragY = 0;
    requestAnimationFrame(LookFrame);
  })();

  // button, label, position, held: down while touched, otherwise a tap (down for a few frames)
  function Button(index, label, css, extraClass) {
    const el = document.createElement('div');
    el.className = 'tc tc-btn ' + (extraClass || '');
    el.textContent = label;
    Object.assign(el.style, css);
    const Down = (e) => { e.preventDefault(); el.classList.add('down'); SetButton(index, true); };
    const Up = () => { el.classList.remove('down'); SetButton(index, false); };
    el.addEventListener('pointerdown', Down);
    el.addEventListener('pointerup', Up);
    el.addEventListener('pointercancel', Up);
    el.addEventListener('pointerleave', Up);
    document.body.appendChild(el);
    return el;
  }

  Button(5,  'Swing', { right: '24px',  bottom: '110px' });          // RB: swing the tool, with the torch: place a torch
  Button(0,  'Jump',  { right: '100px', bottom: '40px' });           // A
  Button(6,  'Run',   { right: '24px',  bottom: '28px' });           // LT, analog run
  Button(4,  'Fire',  { right: '100px', bottom: '130px' }, 'tc-small'); // LB: with the torch, place a campfire
  Button(14, '◀',     { right: '190px', bottom: '40px' }, 'tc-small');  // d-pad left: previous tool
  Button(15, '▶',     { right: '190px', bottom: '100px' }, 'tc-small'); // d-pad right: next tool
  Button(9,  'Play / Stop', { left: '50%', top: '12px', transform: 'translateX(-50%)' }, 'tc-top'); // Start
  Button(16, 'Camera', { right: '16px', top: '12px' }, 'tc-top');   // Guide: first / third person

  window.cengineTouchPad = pad;
})();
