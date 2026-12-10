// Apple Fluid Interfaces physics & gesture primitives for WebView2 / Tauri.
// Parameterized with Apple's designer-friendly (dampingRatio, response) pair
// rather than raw mass/stiffness/damping.

export const SPRING_DEFAULT = Object.freeze({ dampingRatio: 1.0, response: 0.34 });
export const SPRING_SNAPPY = Object.freeze({ dampingRatio: 1.0, response: 0.24 });
export const SPRING_MOMENTUM = Object.freeze({ dampingRatio: 0.8, response: 0.32 });

const MAX_DT = 0.05;
const MAX_SUBSTEP = 1 / 240;
const VALUE_EPS = 0.0008;
const VEL_EPS = 0.004;

const reducedMotionQuery =
  typeof window !== 'undefined' && window.matchMedia
    ? window.matchMedia('(prefers-reduced-motion: reduce)')
    : null;

export function isReducedMotion() {
  return (
    Boolean(reducedMotionQuery && reducedMotionQuery.matches) ||
    document.body.classList.contains('reduced-motion')
  );
}

/**
 * Interruptible 1D spring animation running on requestAnimationFrame.
 * Starts from the live on-screen value and carries continuous velocity across
 * mid-flight target reversals (zero jump, zero "brick wall" velocity cut).
 */
export class Spring1D {
  constructor(initialValue = 0, options = {}) {
    this.value = initialValue;
    this.target = initialValue;
    this.velocity = 0;
    this.dampingRatio = options.dampingRatio ?? SPRING_DEFAULT.dampingRatio;
    this.response = options.response ?? SPRING_DEFAULT.response;
    this.onUpdate = options.onUpdate ?? null;
    this.onRest = options.onRest ?? null;
    this._raf = 0;
    this._lastTime = 0;
    this._reducedFade = null;
  }

  setImmediate(value) {
    this.stop();
    this.value = value;
    this.target = value;
    this.velocity = 0;
    if (this.onUpdate) this.onUpdate(this.value, 0);
  }

  setTarget(nextTarget, options = {}) {
    this.target = nextTarget;
    if (options.dampingRatio !== undefined) this.dampingRatio = options.dampingRatio;
    if (options.response !== undefined) this.response = options.response;
    if (options.velocity !== undefined) this.velocity = options.velocity;

    // Under Reduced Motion, switch to a gentle 180ms non-vestibular cross-fade
    // from the live presentation value with zero overshoot.
    if (isReducedMotion()) {
      this._reducedFade = {
        from: this.value,
        to: nextTarget,
        elapsed: 0,
        duration: 0.18,
      };
      this.velocity = 0;
    } else {
      this._reducedFade = null;
    }

    if (this.isAtRest()) {
      this.value = this.target;
      this.velocity = 0;
      if (this.onUpdate) this.onUpdate(this.value, 0);
      if (this.onRest) this.onRest(this.value);
      return;
    }

    if (!this._raf) {
      this._lastTime = performance.now();
      this._raf = requestAnimationFrame(this._tick);
    }
  }

  isAtRest() {
    if (this._reducedFade) {
      return Math.abs(this.target - this.value) <= VALUE_EPS;
    }
    return (
      Math.abs(this.target - this.value) <= VALUE_EPS &&
      Math.abs(this.velocity) <= VEL_EPS
    );
  }

  stop() {
    if (this._raf) {
      cancelAnimationFrame(this._raf);
      this._raf = 0;
    }
    this._reducedFade = null;
  }

  _tick = (now) => {
    this._raf = 0;
    const rawDt = Math.max(0, (now - this._lastTime) / 1000);
    this._lastTime = now;
    const dt = Math.min(rawDt, MAX_DT);

    if (this._reducedFade) {
      const fade = this._reducedFade;
      fade.elapsed += dt;
      const t = Math.min(1, fade.elapsed / fade.duration);
      // Smooth ease-out cubic for gentle opacity cross-fade
      const eased = 1 - Math.pow(1 - t, 3);
      this.value = fade.from + (fade.to - fade.from) * eased;
      this.velocity = 0;
      if (this.onUpdate) this.onUpdate(this.value, 0);
      if (t >= 1) {
        this.value = this.target;
        this._reducedFade = null;
        if (this.onUpdate) this.onUpdate(this.value, 0);
        if (this.onRest) this.onRest(this.value);
        return;
      }
      this._raf = requestAnimationFrame(this._tick);
      return;
    }

    // Sub-stepped semi-implicit Euler integration for frame-rate independence.
    const response = Math.max(0.06, this.response);
    const omega = (2 * Math.PI) / response;
    const stiffness = omega * omega;
    const damping = 2 * Math.max(0.1, this.dampingRatio) * omega;

    let remaining = dt;
    while (remaining > 0) {
      const step = Math.min(remaining, MAX_SUBSTEP);
      const displacement = this.value - this.target;
      const accel = -stiffness * displacement - damping * this.velocity;
      this.velocity += accel * step;
      this.value += this.velocity * step;
      remaining -= step;
    }

    if (this.isAtRest()) {
      this.value = this.target;
      this.velocity = 0;
      if (this.onUpdate) this.onUpdate(this.value, 0);
      if (this.onRest) this.onRest(this.value);
      return;
    }

    if (this.onUpdate) this.onUpdate(this.value, this.velocity);
    this._raf = requestAnimationFrame(this._tick);
  };
}

/**
 * Pointer-down tactile press with pointer capture and ~10px drag-away cancel
 * hysteresis (§1 Instant Response & §10 Gesture Details).
 *
 * Highlights immediately on pointer-down, cancels cleanly if dragged more than
 * hysteresisPx outside the hit rect, re-engages if dragged back in, and
 * suppresses synthetic click activation if released outside the hysteresis zone.
 */
export function attachTactilePress(el, { hysteresisPx = 10 } = {}) {
  if (!el || el.dataset.tactileBound === '1') return;
  el.dataset.tactileBound = '1';

  let activePointerId = null;
  let inside = false;
  let suppressNextClick = false;
  let suppressResetTimer = 0;

  const isInsideBounds = (clientX, clientY) => {
    const rect = el.getBoundingClientRect();
    return (
      clientX >= rect.left - hysteresisPx &&
      clientX <= rect.right + hysteresisPx &&
      clientY >= rect.top - hysteresisPx &&
      clientY <= rect.bottom + hysteresisPx
    );
  };

  const setPressed = (pressed) => {
    if (pressed) el.setAttribute('data-pressed', 'true');
    else el.removeAttribute('data-pressed');
  };

  el.addEventListener('pointerdown', (e) => {
    if (e.button !== 0 || el.disabled) return;
    activePointerId = e.pointerId;
    inside = true;
    suppressNextClick = false;
    if (suppressResetTimer) {
      clearTimeout(suppressResetTimer);
      suppressResetTimer = 0;
    }
    setPressed(true);
    try {
      el.setPointerCapture(e.pointerId);
    } catch {
      // Synthetic or non-capturable pointers safely fall back.
    }
  });

  el.addEventListener('pointermove', (e) => {
    if (e.pointerId !== activePointerId) return;
    const nowInside = isInsideBounds(e.clientX, e.clientY);
    if (nowInside !== inside) {
      inside = nowInside;
      setPressed(inside);
    }
  });

  const finish = (e, cancelled) => {
    if (e.pointerId !== activePointerId) return;
    const shouldCommit = !cancelled && isInsideBounds(e.clientX, e.clientY);
    activePointerId = null;
    inside = false;
    setPressed(false);
    try {
      if (el.hasPointerCapture(e.pointerId)) {
        el.releasePointerCapture(e.pointerId);
      }
    } catch {
      // Ignore if capture was already released.
    }
    if (!shouldCommit) {
      suppressNextClick = true;
      if (suppressResetTimer) clearTimeout(suppressResetTimer);
      suppressResetTimer = setTimeout(() => {
        suppressNextClick = false;
        suppressResetTimer = 0;
      }, 0);
    }
  };

  el.addEventListener('pointerup', (e) => finish(e, false));
  el.addEventListener('pointercancel', (e) => finish(e, true));
  el.addEventListener('lostpointercapture', (e) => {
    if (e.pointerId !== activePointerId) return;
    activePointerId = null;
    inside = false;
    setPressed(false);
  });

  el.addEventListener(
    'click',
    (e) => {
      if (suppressNextClick) {
        suppressNextClick = false;
        e.preventDefault();
        e.stopImmediatePropagation();
      }
    },
    true
  );
}

/**
 * Anchors a popover's CSS transform-origin directly to the center of its
 * trigger button so enter/exit motion originates from and returns to the source (§7).
 */
export function anchorTransformOrigin(panelEl, triggerEl, fallback = 'top right') {
  if (!panelEl || !triggerEl) return;
  const panelRect = panelEl.getBoundingClientRect();
  const triggerRect = triggerEl.getBoundingClientRect();
  if (panelRect.width <= 0 || panelRect.height <= 0 || triggerRect.width <= 0) {
    panelEl.style.transformOrigin = fallback;
    return;
  }
  const ox = triggerRect.left + triggerRect.width / 2 - panelRect.left;
  const oy = triggerRect.top + triggerRect.height / 2 - panelRect.top;
  panelEl.style.transformOrigin = `${ox.toFixed(1)}px ${oy.toFixed(1)}px`;
}

/**
 * Clamps a numeric value to [min, max].
 */
export function clamp(v, min, max) {
  return Math.max(min, Math.min(max, v));
}
