// The Apps page: lists the apps in shellix-repo from its apps.json, opens Shellix to install them, and copies commands
(function(){
  var REPO = 'https://shellix-repo.jasjudge.com';
  var list = document.getElementById('apps'), count = document.getElementById('count');

  function copy(button, text){
    function done(){ button.classList.add('done'); var t = button.textContent; button.textContent = 'Copied';
      setTimeout(function(){ button.classList.remove('done'); button.textContent = t; }, 1600); }
    if (navigator.clipboard) navigator.clipboard.writeText(text).then(done, function(){});
  }
  document.addEventListener('click', function(e){
    var b = e.target.closest('button.copy'); if (!b) return;
    var from = b.getAttribute('data-copy-from');
    copy(b, from ? document.getElementById(from).textContent : b.getAttribute('data-copy'));
  });

  // Install buttons open Shellix, which types the command. If it doesn't open, the command is copied instead.
  // Only iPhones and iPads can have Shellix (an iPad says it's a Mac, but has a touch screen).
  var ios = /iPhone|iPad|iPod/.test(navigator.userAgent) || (/Macintosh/.test(navigator.userAgent) && navigator.maxTouchPoints > 1);
  // Resolves to true when the page is left for another app, or false after 2 seconds
  function opened(){
    return new Promise(function(done){
      function end(left){
        clearTimeout(timer);
        document.removeEventListener('visibilitychange', hidden);
        removeEventListener('pagehide', gone);
        done(left);
      }
      function gone(){ end(true); }
      function hidden(){ if (document.hidden) end(true); }
      var timer = setTimeout(function(){ end(document.hidden); }, 2000);
      document.addEventListener('visibilitychange', hidden);
      addEventListener('pagehide', gone);
    });
  }
  function installButton(name){
    var command = 'apk add ' + name, a = el('a', 'copy install', 'Install'), busy = false;
    a.href = 'shellix://type?command=' + encodeURIComponent(command);
    a.setAttribute('aria-label', 'Install ' + name);
    a.addEventListener('click', async function(e){
      if (!ios) e.preventDefault();
      if (busy) return;
      busy = true;
      var left = ios ? opened() : Promise.resolve(false), copied = false;
      // Safari only allows copying that starts during the tap, so it starts now and gets its text later
      var text = left.then(function(l){ if (l) throw new Error('opened'); return new Blob([command], {type: 'text/plain'}); });
      text.catch(function(){});
      try { await navigator.clipboard.write([new ClipboardItem({'text/plain': text})]); copied = true; } catch (err) {}
      if (!await left) {
        a.textContent = copied ? 'Copied' : command;
        a.classList.toggle('done', copied);
        await new Promise(function(r){ setTimeout(r, copied ? 1600 : 6000); });
        a.textContent = 'Install';
        a.classList.remove('done');
      }
      busy = false;
    });
    return a;
  }

  // A command: the address may wrap anywhere, the parts after " | " stay on one line (never breaking inside "--")
  function setCmd(id, text){
    var code = document.getElementById(id); code.textContent = '';
    text.split(' | ').forEach(function(part, i){
      if (i) code.appendChild(document.createTextNode(' | '));
      var s = document.createElement('span'); s.className = i ? 'nb' : 'wrap'; s.textContent = part; code.appendChild(s);
    });
  }
  setCmd('install', document.getElementById('install').textContent);
  setCmd('remove', document.getElementById('remove').textContent);
  setCmd('claude-install', document.getElementById('claude-install').textContent);
  setCmd('claude-remove', document.getElementById('claude-remove').textContent);

  function el(tag, cls, text){ var e = document.createElement(tag); if (cls) e.className = cls; if (text != null) e.textContent = text; return e; }

  fetch(REPO + '/apps.json', {cache: 'no-cache'}).then(function(r){ if (!r.ok) throw r; return r.json(); }).then(function(data){
    list.textContent = '';
    if (data.add_link) document.getElementById('add').href = data.add_link;
    if (data.install) setCmd('install', data.install);
    if (data.remove) setCmd('remove', data.remove);
    var apps = data.apps || [];
    count.textContent = apps.length ? '(' + apps.length + ')' : '';
    if (!apps.length) { list.appendChild(el('li', 'muted', 'No apps yet.')); return; }
    apps.forEach(function(a){
      var li = el('li', 'app'), head = el('div', 'app-head'), h = el('h3');
      if (/^https:\/\//.test(a.url || '')) { var link = el('a', null, a.name); link.href = a.url; h.appendChild(link); }
      else h.textContent = a.name;
      head.appendChild(h); head.appendChild(el('span', 'ver', a.version)); head.appendChild(installButton(a.name));
      li.appendChild(head); li.appendChild(el('p', null, a.description));
      list.appendChild(li);
    });
  }).catch(function(){
    list.textContent = '';
    var li = el('li', 'muted', 'The list didn’t load. See it on '), a = el('a', null, 'shellix-repo.jasjudge.com');
    a.href = REPO + '/'; li.appendChild(a); li.appendChild(document.createTextNode('.')); list.appendChild(li);
  });
})();
