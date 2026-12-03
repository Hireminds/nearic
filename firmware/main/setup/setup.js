'use strict';

const byId = id => document.getElementById(id);
const views = ['progress', 'networks', 'password'].map(byId);
const key = byId('key');
const choices = byId('choices');
const decoder = new TextDecoder();
const encoder = new TextEncoder();
let status = null;
let selected = null;
let busy = false;
let reachable = true;
let connecting = false;
let submittedSelection = false;
let passwordError = '';
let requestError = '';
let networkIds = null;
let generation = 0;

const errors = {
  2: 'Не удалось подключиться к защищённой сети. Проверьте пароль и попробуйте ещё раз.',
  3: 'Сеть стала недоступна. Выберите другую или обновите список.',
  4: 'Не удалось подключиться. Проверьте сеть и повторите.',
  5: 'Не удалось сохранить сеть. Попробуйте ещё раз.',
  6: 'Не удалось подтвердить сохранение сети. Проверьте экран Nearic.',
  8: 'Не удалось вернуться в прежнюю сеть. Проверьте экран Nearic.',
};

function showView(id) {
  for (const view of views) view.hidden = view.id !== id;
}

function setCopy(id, text) {
  const element = byId(id);
  if (element.textContent !== text) element.textContent = text;
}

function showNotice(id, text) {
  setCopy(id, text);
  byId(id).hidden = !text;
}

function showProgress(title, note) {
  setCopy('progress-title', title);
  setCopy('progress-note', note);
  showView('progress');
}

function networkName(network) {
  const bytes = network.ssid_hex.match(/.{2}/g) || [];
  return decoder.decode(Uint8Array.from(bytes, byte => Number.parseInt(byte, 16)));
}

function requiresPassword(network) {
  // The status endpoint returns ESP-IDF wifi_auth_mode_t. Open and OWE
  // networks accept an empty body.
  return network.auth !== 0 && network.auth !== 9;
}

function clearSelection() {
  key.value = '';
  key.type = 'password';
  byId('eye-slash').setAttribute('hidden', '');
  byId('visibility').setAttribute('aria-label', 'Показать пароль');
  selected = null;
  submittedSelection = false;
  passwordError = '';
  requestError = '';
}

function renderNetworks() {
  const ids = status.networks.map(network => network.id).join(',');
  if (ids !== networkIds) {
    networkIds = ids;
    choices.replaceChildren();
    for (const network of status.networks) {
      const button = document.createElement('button');
      button.type = 'button';
      button.className = 'network';
      button.append(byId('wifi').content.cloneNode(true));
      const name = document.createElement('span');
      name.textContent = networkName(network);
      button.append(name);
      button.addEventListener('click', () => {
        clearSelection();
        selected = network;
        render();
        (requiresPassword(network) ? key : byId('submit')).focus();
      });
      const item = document.createElement('li');
      item.append(button);
      choices.append(item);
    }
  }

  let note = requestError;
  if (!note && status.state === 'retry' && status.trial >= 0) {
    note = errors[status.trial] || 'Не удалось подключиться. Попробуйте ещё раз.';
  }
  if (!note && status.networks.length === 0) {
    note = 'Пока нет доступных сетей. Обновите список.';
  }
  showNotice('scan-error', note);
  byId('rescan').disabled = busy;
  showView('networks');
}

function renderPassword() {
  setCopy('network-name', networkName(selected));
  byId('password-control').hidden = !requiresPassword(selected);
  const failure = submittedSelection && status.state === 'retry' && status.trial >= 0;
  const message = passwordError || requestError || (failure
    ? (errors[status.trial] || 'Не удалось подключиться. Попробуйте ещё раз.')
    : '');
  showNotice('connect-error', message);
  key.setAttribute('aria-invalid', String(Boolean(passwordError)));
  if (message) key.setAttribute('aria-describedby', 'connect-error');
  else key.removeAttribute('aria-describedby');
  byId('submit').disabled = busy;
  showView('password');
}

function render() {
  if (!reachable && (connecting || status?.state === 'closing' || status?.state === 'connected')) {
    showProgress('Продолжите на Nearic',
      'Если колонка снова показывает настройку Wi-Fi, вернитесь в сеть Nearic. Код привязки появится после подключения к сервису.');
  } else if (!reachable) {
    showProgress('Вернитесь в сеть Nearic',
      'Подключите телефон к временной сети Nearic. Страница обновится автоматически.');
  } else if (connecting || status?.state === 'connecting') {
    showProgress('Подключаем Nearic…', selected ? networkName(selected) : 'Проверьте следующий шаг на колонке.');
  } else if (!status || status.state === 'opening' || status.state === 'scanning') {
    showProgress('Ищем сети Wi-Fi…', 'Доступные сети появятся здесь.');
  } else if (status.state === 'ready' || status.state === 'retry') {
    if (selected && status.networks.some(network => network.id === selected.id)) renderPassword();
    else renderNetworks();
  } else {
    showProgress('Продолжите на Nearic', 'Следующий шаг появится на колонке.');
  }
}

async function fetchLocal(path, options) {
  const controller = new AbortController();
  const timer = setTimeout(() => controller.abort(), 2500);
  try {
    const response = await fetch(path, { ...options, cache: 'no-store', signal: controller.signal });
    return options.method === 'GET' && response.ok ? await response.json() : response.status;
  } finally {
    clearTimeout(timer);
  }
}

async function refresh() {
  const requestedGeneration = generation;
  if (!busy) {
    try {
      const snapshot = await fetchLocal('/api/wifi', { method: 'GET' });
      if (requestedGeneration === generation) {
        reachable = typeof snapshot === 'object';
        if (reachable) {
          status = snapshot;
          connecting = snapshot.state === 'connecting';
        }
        render();
      }
    } catch {
      if (requestedGeneration === generation) {
        reachable = false;
        render();
      }
    }
  }
  setTimeout(refresh, 900);
}

async function post(path, body, network) {
  if (busy) return;
  const headers = { 'Content-Type': 'application/octet-stream' };
  if (network) headers['X-Nearic-Network'] = String(network.id);
  generation++;
  busy = true;
  connecting = network !== null;
  requestError = '';
  render();
  try {
    const result = await fetchLocal(path, { method: 'POST', headers, body });
    if (result !== 202) {
      requestError = 'Не удалось отправить настройки. Попробуйте ещё раз.';
      connecting = false;
    } else {
      status = null;
    }
  } catch {
    reachable = false;
  } finally {
    busy = false;
    if (body) body.fill(0);
    render();
  }
}

key.addEventListener('input', () => {
  if (passwordError) {
    passwordError = '';
    render();
  }
});

byId('visibility').addEventListener('click', event => {
  const reveal = key.type === 'password';
  key.type = reveal ? 'text' : 'password';
  byId('eye-slash').toggleAttribute('hidden', !reveal);
  event.currentTarget.setAttribute('aria-label', reveal ? 'Скрыть пароль' : 'Показать пароль');
});
byId('back').addEventListener('click', () => {
  clearSelection();
  render();
  (choices.querySelector('button') || byId('rescan')).focus();
});
byId('rescan').addEventListener('click', () => {
  clearSelection();
  post('/api/wifi/scan', null, null);
});
byId('connect').addEventListener('submit', event => {
  event.preventDefault();
  if (!selected || busy) return;
  const password = encoder.encode(requiresPassword(selected) ? key.value : '');
  if (password.length > 64 || (requiresPassword(selected) && password.length === 0)) {
    passwordError = password.length === 0 ? 'Введите пароль.' : 'Пароль не должен превышать 64 байта.';
    password.fill(0);
    render();
    key.focus();
    return;
  }
  passwordError = '';
  key.value = '';
  submittedSelection = true;
  post('/api/wifi/connect', password, selected);
});
refresh();
