// Apply saved preferences before first paint. Only same-origin code runs.
(function () {
  try {
    var saved = document.querySelector('meta[name="volundex-ui"]').content;
    if (saved) {
      saved = JSON.parse(saved);
      for (var k in saved) if (k.indexOf('volundex.') === 0) localStorage.setItem(k, saved[k]);
    }
  } catch (e) {}
  try {
    var t = localStorage.getItem('volundex.theme') || 'auto';
    var d = localStorage.getItem('volundex.density') || 'comfortable';
    var c = localStorage.getItem('volundex.complexity') || 'normal';
    if (c !== 'simple' && c !== 'expert') c = 'normal';
    var l = localStorage.getItem('volundex.lang') ||
      String((navigator.languages && navigator.languages[0]) || navigator.language || 'en').toLowerCase().slice(0, 2);
    if (['en', 'nl', 'de', 'fr', 'es'].indexOf(l) < 0) l = 'en';
    document.documentElement.setAttribute('lang', l);
    document.documentElement.setAttribute('data-theme', t);
    document.documentElement.setAttribute('data-density', d);
    document.documentElement.setAttribute('data-complexity', c);
  } catch (e) {}
})();
