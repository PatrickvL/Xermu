// Tabs, copy buttons, theme switch and the section marker in the top bar.
(function () {
  "use strict";

  // Tabs (WAI-ARIA pattern: arrow keys move, only the selected tab is in the tab order).
  document.querySelectorAll("[data-tabs]").forEach(function (box) {
    var tabs = Array.prototype.slice.call(box.querySelectorAll('[role="tab"]'));
    function select(tab, focus) {
      tabs.forEach(function (t) {
        var on = t === tab;
        t.setAttribute("aria-selected", on ? "true" : "false");
        t.tabIndex = on ? 0 : -1;
        document.getElementById(t.getAttribute("aria-controls")).hidden = !on;
      });
      if (focus) tab.focus();
    }
    tabs.forEach(function (tab, i) {
      tab.addEventListener("click", function () { select(tab, false); });
      tab.addEventListener("keydown", function (e) {
        var n = tabs.length, j = -1;
        if (e.key === "ArrowRight") j = (i + 1) % n;
        else if (e.key === "ArrowLeft") j = (i + n - 1) % n;
        else if (e.key === "Home") j = 0;
        else if (e.key === "End") j = n - 1;
        if (j >= 0) { e.preventDefault(); select(tabs[j], true); }
      });
    });
  });

  // Copy buttons.
  document.querySelectorAll(".copy").forEach(function (btn) {
    btn.addEventListener("click", function () {
      var text = btn.parentNode.querySelector("pre").textContent;
      var done = function () {
        btn.textContent = "Copied";
        setTimeout(function () { btn.textContent = "Copy"; }, 1500);
      };
      if (navigator.clipboard && navigator.clipboard.writeText) {
        navigator.clipboard.writeText(text).then(done, function () {});
      }
    });
  });

  // Theme: follows the system until the button is used.
  var root = document.documentElement;
  var themeBtn = document.getElementById("theme");
  if (themeBtn) {
    themeBtn.addEventListener("click", function () {
      var current = root.dataset.theme ||
        (window.matchMedia("(prefers-color-scheme: light)").matches ? "light" : "dark");
      var next = current === "light" ? "dark" : "light";
      root.dataset.theme = next;
      try { localStorage.setItem("xermu-theme", next); } catch (e) {}
    });
  }

  // Mark the section in view in the top bar.
  var links = {};
  document.querySelectorAll('.nav a[href^="#"]').forEach(function (a) {
    links[a.getAttribute("href").slice(1)] = a;
  });
  if ("IntersectionObserver" in window) {
    var io = new IntersectionObserver(function (entries) {
      entries.forEach(function (en) {
        if (!en.isIntersecting) return;
        Object.keys(links).forEach(function (id) {
          links[id].classList.toggle("on", id === en.target.id);
        });
      });
    }, { rootMargin: "-45% 0px -50% 0px" });
    Object.keys(links).forEach(function (id) {
      var sec = document.getElementById(id);
      if (sec) io.observe(sec);
    });
  }

  // Screenshot cycle in the hero: advances every 6 s on a timer (a dot click
  // restarts the timer). With reduced motion the images switch without the fade.
  document.querySelectorAll("[data-cycle]").forEach(function (fig) {
    var imgs = Array.prototype.slice.call(fig.querySelectorAll(".shot-frame img"));
    var cap = fig.querySelector(".cycle-cap");
    var dotsBox = fig.querySelector(".cycle-dots");
    if (imgs.length < 2) return;
    var cur = 0, timer = null;
    var dots = imgs.map(function (img, i) {
      var b = document.createElement("button");
      b.type = "button";
      b.setAttribute("aria-label", "Screenshot " + (i + 1) + " of " + imgs.length);
      b.addEventListener("click", function () { show(i); restart(); });
      dotsBox.appendChild(b);
      return b;
    });
    dotsBox.hidden = false;
    function show(i) {
      cur = i;
      imgs.forEach(function (img, j) {
        img.classList.toggle("is-on", j === i);
        img.setAttribute("aria-hidden", j === i ? "false" : "true");
      });
      dots.forEach(function (d, j) { d.setAttribute("aria-current", j === i ? "true" : "false"); });
      if (cap) cap.textContent = imgs[i].getAttribute("data-caption") || "";
    }
    function restart() {
      if (timer) clearInterval(timer);
      timer = setInterval(function () { if (!document.hidden) show((cur + 1) % imgs.length); }, 6000);
    }
    show(0);
    restart();
  });
})();
