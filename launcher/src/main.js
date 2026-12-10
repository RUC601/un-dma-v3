import './styles.css';
import { invoke } from '@tauri-apps/api/core';
import { listen } from '@tauri-apps/api/event';
import {
  Spring1D,
  SPRING_DEFAULT,
  SPRING_SNAPPY,
  SPRING_MOMENTUM,
  attachTactilePress,
  anchorTransformOrigin,
  clamp,
  isReducedMotion,
} from './spring.js';

const $ = (id) => document.getElementById(id);

let language = 1;
let update = { phase: 'idle' };
let availableVersion = '';
let launching = false;
let accountTouched = false;

const EYE_OPEN_SVG =
  '<path d="M2 12s3.5-7 10-7 10 7 10 7-3.5 7-10 7S2 12 2 12Z"/><circle cx="12" cy="12" r="3"/>';
const EYE_CLOSED_SVG =
  '<path d="M9.88 9.88a3 3 0 1 0 4.24 4.24"/><path d="M10.73 5.08A10.43 10.43 0 0 1 12 5c6.5 0 10 7 10 7a13.16 13.16 0 0 1-1.67 2.68"/><path d="M6.61 6.61A13.526 13.526 0 0 0 2 12s3.5 7 10 7a9.74 9.74 0 0 0 5.39-1.61"/><path d="m2 2 20 20"/>';

// Bind instant pointer-down feedback + 10px drag-away cancel hysteresis (§1, §10)
function bindTactileButtons() {
  document.querySelectorAll('#un-login-final button').forEach((btn) => {
    attachTactilePress(btn, { hysteresisPx: 10 });
  });
}
bindTactileButtons();

// Update scroll-edge fade mask attribute only when content actually overflows (§12)
function syncScrollMask(el) {
  if (!el) return;
  const scrollable = el.scrollHeight > el.clientHeight + 2;
  el.setAttribute('data-scrollable', String(scrollable));
}

// ---------- Interruptible Spring-Driven Materialize Controller (§3, §4, §7, §12) ----------

function createMaterializeSpring(panelEl, {
  triggerEl = null,
  fallbackOrigin = 'top right',
  offsetY = -8,
  minScale = 0.92,
  maxBlur = 8,
  openSpring = SPRING_SNAPPY,
  closeSpring = SPRING_DEFAULT,
  onProgress = null,
} = {}) {
  let open = false;

  const applyFrame = (p) => {
    const progress = clamp(p, 0, 1.08);
    const opacity = clamp(progress, 0, 1);
    if (isReducedMotion()) {
      panelEl.style.opacity = opacity.toFixed(3);
      panelEl.style.transform = 'none';
      panelEl.style.filter = 'none';
    } else {
      const y = (1 - progress) * offsetY;
      const scale = minScale + (1 - minScale) * progress;
      const blur = Math.max(0, (1 - opacity) * maxBlur);
      panelEl.style.opacity = opacity.toFixed(3);
      panelEl.style.transform = `translate3d(0, ${y.toFixed(2)}px, 0) scale(${scale.toFixed(4)})`;
      panelEl.style.filter = blur > 0.15 ? `blur(${blur.toFixed(2)}px)` : 'none';
    }
    if (onProgress) onProgress(progress);
  };

  const spring = new Spring1D(0, {
    ...openSpring,
    onUpdate: (v) => applyFrame(v),
    onRest: (v) => {
      if (!open && v <= 0.01) {
        panelEl.hidden = true;
        panelEl.style.pointerEvents = '';
      }
    },
  });

  return {
    isOpen: () => open,
    setOpen(nextOpen, { focusOnClose = false } = {}) {
      if (open === nextOpen) return;
      open = nextOpen;
      if (triggerEl) triggerEl.setAttribute('aria-expanded', String(open));

      if (open) {
        panelEl.hidden = false;
        panelEl.style.pointerEvents = 'auto';
        if (triggerEl) {
          anchorTransformOrigin(panelEl, triggerEl, fallbackOrigin);
        } else {
          panelEl.style.transformOrigin = fallbackOrigin;
        }
        // Apply current live presentation value before kicking spring so there's zero flash.
        applyFrame(spring.value);
        spring.setTarget(1, openSpring);
      } else {
        panelEl.style.pointerEvents = 'none';
        spring.setTarget(0, closeSpring);
        if (focusOnClose && triggerEl) triggerEl.focus();
      }
    },
    closeImmediate() {
      open = false;
      if (triggerEl) triggerEl.setAttribute('aria-expanded', 'false');
      spring.setImmediate(0);
      panelEl.hidden = true;
      panelEl.style.pointerEvents = '';
    },
  };
}

// 1. Language Popover Spring (anchored to #unf-language-trigger, symmetric up/down path)
const languageChevron = $('unf-language-trigger').querySelector('.unf-chevron');
const languagePopover = createMaterializeSpring($('unf-language-popup'), {
  triggerEl: $('unf-language-trigger'),
  fallbackOrigin: 'bottom center',
  offsetY: 8,
  minScale: 0.92,
  maxBlur: 7,
  openSpring: SPRING_SNAPPY,
  closeSpring: SPRING_DEFAULT,
  onProgress: (p) => {
    if (!languageChevron) return;
    if (isReducedMotion()) {
      languageChevron.style.transform = p > 0.5 ? 'rotate(180deg)' : 'none';
    } else {
      languageChevron.style.transform = `rotate(${(clamp(p, 0, 1) * 180).toFixed(1)}deg)`;
    }
  },
});

// 2. Update Panel Spring (anchored to #update trigger, symmetric down/up materialize)
const updatePopover = createMaterializeSpring($('update-panel'), {
  triggerEl: $('update'),
  fallbackOrigin: 'top right',
  offsetY: -8,
  minScale: 0.92,
  maxBlur: 8,
  openSpring: SPRING_SNAPPY,
  closeSpring: SPRING_DEFAULT,
});

// 3. Error Toast Spring (anchored to top edge, interruptible dismiss/re-show)
const errorToast = createMaterializeSpring($('error'), {
  fallbackOrigin: 'top center',
  offsetY: -10,
  minScale: 0.96,
  maxBlur: 6,
  openSpring: SPRING_SNAPPY,
  closeSpring: SPRING_DEFAULT,
});

// 4. Smooth Spring Progress Bar for Download Progress
const downloadProgressSpring = new Spring1D(0, {
  ...SPRING_DEFAULT,
  onUpdate: (pct) => {
    const clamped = clamp(pct, 0, 100);
    $('update-progress-fill').style.width = `${clamped.toFixed(2)}%`;
    $('update-progress-pct').textContent = `${Math.round(clamped)}%`;
  },
});

// 5. Launch / Authorize Button State Morph Spring
const authorizeBtn = $('unf-authorize');
const authorizeMorphSpring = new Spring1D(0, {
  ...SPRING_DEFAULT,
  onUpdate: (v) => {
    if (isReducedMotion()) {
      authorizeBtn.style.transform = '';
      return;
    }
    // Subtle physical breathing compression during authorizing state,
    // releasing cleanly with momentum snap on completion.
    if (authorizeBtn.matches(':active') || authorizeBtn.getAttribute('data-pressed') === 'true') {
      return;
    }
    const scale = 1 - v * 0.015;
    authorizeBtn.style.transform = Math.abs(v) > 0.002 ? `scale(${scale.toFixed(4)})` : '';
  },
});

// ---------- Error & Inline Validation (§16 Four Feedback Types) ----------

function showError(e) {
  const msg = String(e || '');
  $('error-text').textContent = msg;
  errorToast.setOpen(true);
  requestAnimationFrame(() => syncScrollMask($('error-text')));
}

function dismissError() {
  errorToast.setOpen(false);
}

$('error-dismiss').onclick = () => dismissError();

function validateAccountInline({ forceShow = false } = {}) {
  const input = $('unf-account');
  const hint = $('unf-account-hint');
  const hintText = $('unf-account-hint-text');
  const en = language === 0;
  const trimmed = input.value.trim();

  if (forceShow) accountTouched = true;
  const invalid = accountTouched && trimmed.length === 0;

  input.setAttribute('aria-invalid', String(invalid));
  hintText.textContent = invalid
    ? en
      ? 'Enter your username to continue'
      : '请输入账号后再继续'
    : '';
  hint.setAttribute('data-visible', String(invalid));
  return !invalid;
}

$('unf-account').addEventListener('input', () => {
  if (accountTouched) validateAccountInline();
});
$('unf-account').addEventListener('blur', () => {
  accountTouched = true;
  validateAccountInline();
});

// ---------- Localization & Labels ----------

function setAuthorizeVisualState(state) {
  const en = language === 0;
  authorizeBtn.setAttribute('data-state', state);
  const label = $('unf-authorize-label');
  if (state === 'authorizing') {
    label.textContent = en ? 'Authorizing…' : '正在授权…';
    authorizeMorphSpring.setTarget(1, SPRING_DEFAULT);
  } else if (state === 'success') {
    label.textContent = en ? 'Authorized' : '授权成功';
    authorizeMorphSpring.setTarget(0, SPRING_MOMENTUM);
  } else {
    label.textContent = en ? 'Authorize' : '授权';
    authorizeMorphSpring.setTarget(0, SPRING_DEFAULT);
  }
}

function labels() {
  const en = language === 0;
  document.documentElement.lang = document.querySelector('.unf-window').lang = en ? 'en' : 'zh-CN';
  $('unf-title').textContent = en ? 'Sign In' : '登录';
  $('unf-account-label').textContent = en ? 'Username' : '账号';
  $('unf-password-label').textContent = en ? 'Password' : '密码';
  $('unf-language-label').textContent = en ? 'English' : '中文';
  $('close').title = $('close').ariaLabel = en ? 'Close' : '关闭';
  $('error-dismiss').ariaLabel = en ? 'Dismiss alert' : '关闭提示';

  const pwVisible = $('unf-password').type === 'text';
  $('unf-eye').ariaLabel = pwVisible
    ? en ? 'Hide password' : '隐藏密码'
    : en ? 'Show password' : '显示密码';
  $('unf-eye-icon').innerHTML = pwVisible ? EYE_OPEN_SVG : EYE_CLOSED_SVG;

  document.querySelectorAll('[data-language]').forEach((b) => {
    b.setAttribute('aria-pressed', String((b.dataset.language === 'en' ? 0 : 1) === language));
  });

  setAuthorizeVisualState(launching ? 'authorizing' : authorizeBtn.getAttribute('data-state') || 'idle');
  validateAccountInline();
  renderUpdate(update);
}

// ---------- Interactive Controls ----------

function closeLanguage(focus = false) {
  languagePopover.setOpen(false, { focusOnClose: focus });
}

function closeUpdate(focus = false) {
  updatePopover.setOpen(false, { focusOnClose: focus });
}

$('unf-eye').onclick = () => {
  const p = $('unf-password');
  p.type = p.type === 'text' ? 'password' : 'text';
  $('unf-eye').ariaPressed = String(p.type === 'password');
  labels();
};

$('unf-language-trigger').onclick = () => {
  const nextOpen = !languagePopover.isOpen();
  if (nextOpen) closeUpdate();
  languagePopover.setOpen(nextOpen);
  if (nextOpen) {
    const activeItem = $('unf-language-popup').querySelector('[aria-pressed="true"]');
    if (activeItem) activeItem.focus();
  }
};

document.querySelectorAll('[data-language]').forEach((b) => {
  b.onclick = async () => {
    language = b.dataset.language === 'en' ? 0 : 1;
    labels();
    closeLanguage(true);
    try {
      await invoke('set_language', { language });
    } catch (e) {
      showError(e);
    }
  };
});

$('update').onclick = () => {
  const nextOpen = !updatePopover.isOpen();
  if (nextOpen) closeLanguage();
  updatePopover.setOpen(nextOpen);
  if (nextOpen) {
    requestAnimationFrame(() => syncScrollMask($('update-status')));
  }
};

document.addEventListener('pointerdown', (e) => {
  if (!e.target.closest('.unf-language') && languagePopover.isOpen()) closeLanguage();
  if (!e.target.closest('#update-panel') && !e.target.closest('#update') && updatePopover.isOpen()) {
    closeUpdate();
  }
});

document.addEventListener('keydown', (e) => {
  if (e.key === 'Escape') {
    if (errorToast.isOpen()) dismissError();
    else if (updatePopover.isOpen()) closeUpdate(true);
    else if (languagePopover.isOpen()) closeLanguage(true);
  }
});

async function authorize() {
  if (launching) return;
  if (!validateAccountInline({ forceShow: true })) {
    $('unf-account').focus();
    return;
  }
  launching = true;
  dismissError();
  authorizeBtn.disabled = true;
  setAuthorizeVisualState('authorizing');
  try {
    await invoke('authorize', { username: $('unf-account').value.trim() });
    setAuthorizeVisualState('success');
    setTimeout(() => {
      if (!launching) setAuthorizeVisualState('idle');
    }, 900);
  } catch (e) {
    setAuthorizeVisualState('idle');
    showError(e);
  } finally {
    launching = false;
    authorizeBtn.disabled = false;
    if (authorizeBtn.getAttribute('data-state') === 'authorizing') {
      setAuthorizeVisualState('idle');
    }
  }
}

$('unf-form').onsubmit = (e) => {
  e.preventDefault();
  authorize();
};

$('close').onclick = () => invoke('close_launcher').catch(showError);

// ---------- Update Flow & Status Telemetry ----------

function formatBytes(bytes) {
  if (!bytes || bytes <= 0) return '0 MB';
  return `${(bytes / (1024 * 1024)).toFixed(1)} MB`;
}

function renderUpdate(s) {
  if (s.phase === 'current') availableVersion = '';
  else if (s.version) availableVersion = s.version;
  update = s;

  const en = language === 0;
  const shouldHide = !availableVersion || ['idle', 'current', 'checking'].includes(s.phase);
  $('update').hidden = shouldHide;
  $('update').setAttribute('data-phase', s.phase || 'idle');
  $('update-panel').setAttribute('data-phase', s.phase || 'idle');
  if (shouldHide) updatePopover.closeImmediate();

  const tips = en
    ? {
        available: 'Update available',
        downloading: 'Downloading update',
        ready: 'Update ready to install',
        error: 'Update failed · Click to retry',
        stopping: 'Saving and closing',
      }
    : {
        available: '发现新版本',
        downloading: '正在下载更新',
        ready: '更新已就绪',
        error: '更新失败 · 点击重试',
        stopping: '正在保存并关闭',
      };
  $('update').title = $('update').ariaLabel =
    tips[s.phase] || (en ? 'Update available' : '发现新版本');

  const ver = s.version || availableVersion;
  const titles = en
    ? {
        available: 'Update Available',
        downloading: 'Downloading Update',
        ready: 'Update Ready',
        error: 'Update Failed',
        stopping: 'Preparing Restart',
      }
    : {
        available: '发现新版本',
        downloading: '正在下载更新',
        ready: '更新已就绪',
        error: '更新失败',
        stopping: '正在准备重启',
      };
  $('update-title').textContent = titles[s.phase] || (en ? 'Software Update' : '发现新版本');
  $('update-version-pill').textContent = ver ? `v${ver}` : '';
  $('update-version-pill').hidden = !ver;

  const names = en
    ? {
        available: 'A newer release is ready to download.',
        downloading: 'Downloading verified package…',
        ready: 'Verified and ready to restart.',
        error: 'Update check or download failed.',
        stopping: 'Saving settings and closing runtime…',
      }
    : {
        available: '检测到新版本，可立即下载更新。',
        downloading: '正在下载并校验更新包…',
        ready: '更新包已校验完成，重启即可生效。',
        error: '更新检查或下载失败。',
        stopping: '正在保存配置并关闭主程序…',
      };
  $('update-status').textContent = s.error || names[s.phase] || '';
  syncScrollMask($('update-status'));

  const isDownloading = s.phase === 'downloading';
  $('update-progress-block').hidden = !isDownloading;
  $('download').hidden = !isDownloading;

  if (isDownloading) {
    if (s.total && s.total > 0) {
      const pct = clamp((s.received / s.total) * 100, 0, 100);
      $('download').value = pct;
      $('update-progress-track').setAttribute('data-indeterminate', 'false');
      $('update-progress-label').textContent = `${formatBytes(s.received)} / ${formatBytes(s.total)}`;
      downloadProgressSpring.setTarget(pct, SPRING_DEFAULT);
    } else {
      $('download').removeAttribute('value');
      $('update-progress-track').setAttribute('data-indeterminate', 'true');
      $('update-progress-label').textContent = en ? 'Downloading…' : '下载中…';
      $('update-progress-pct').textContent = '…';
    }
  } else {
    downloadProgressSpring.setImmediate(0);
  }

  const actionBtn = $('update-action');
  actionBtn.disabled = ['downloading', 'stopping'].includes(s.phase);
  actionBtn.textContent =
    s.phase === 'ready'
      ? en ? 'Restart & Update' : '重启并更新'
      : s.phase === 'error'
        ? en ? 'Retry' : '重试'
        : s.phase === 'downloading'
          ? en ? 'Downloading…' : '正在下载…'
          : s.phase === 'stopping'
            ? en ? 'Restarting…' : '正在重启…'
            : en ? 'Download Update' : '下载更新';
}

$('update-action').onclick = () =>
  invoke(
    update.phase === 'ready'
      ? 'install_update'
      : update.phase === 'error'
        ? 'check_update'
        : 'download_update'
  ).catch((e) => renderUpdate({ ...update, phase: 'error', error: String(e) }));

// ---------- Preferences & Accessibility Mirroring (§14) ----------

function applyPreferences(preferences) {
  if (!preferences || typeof preferences !== 'object') return;
  const reducedMotion = preferences.reducedMotion === true;
  const reducedTransparency = preferences.reducedTransparency === true;
  const highContrast = preferences.highContrast === true;
  const glass = preferences.loginGlass !== false && !reducedTransparency && !highContrast;

  language = preferences.language ?? language;
  document.body.classList.toggle('glass', glass);
  document.body.classList.toggle('native-acrylic', glass && preferences.nativeAcrylic === true);
  document.body.classList.toggle('reduced-motion', reducedMotion);
  document.body.classList.toggle('reduced-transparency', reducedTransparency);
  document.body.classList.toggle('high-contrast', highContrast);
  labels();
}

await listen('runtime-error', (e) => showError(e.payload));
await listen('update-state', (e) => renderUpdate(e.payload));
await listen('preferences', (e) => applyPreferences(e.payload));

try {
  applyPreferences(await invoke('preferences'));
} catch (e) {
  showError(e);
}

try {
  await invoke('check_update');
} catch (e) {
  renderUpdate({ phase: 'error', error: String(e) });
}
