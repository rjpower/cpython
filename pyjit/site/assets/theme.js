(function () {
  var theme = "light";
  try {
    var saved = localStorage.getItem("pyjit-theme");
    var prefersDark = window.matchMedia && window.matchMedia("(prefers-color-scheme: dark)").matches;
    theme = saved || (prefersDark ? "dark" : "light");
  } catch (e) {
    theme = "light";
  }
  document.documentElement.setAttribute("data-theme", theme);
})();
