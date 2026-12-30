/* Before the first paint: the theme chosen earlier, else that of the system. */
(function () {
  var t = null;
  try { t = localStorage.getItem('theme'); } catch (e) { /* storage may be off */ }
  if (t) document.documentElement.dataset.theme = t;
})();
