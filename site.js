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

  // Screenshot gallery in the hero: every capture in turn, one every 6 s.
  // Pauses while the pointer is over it or focus is inside it, and stays
  // paused after the pause button; with reduced motion it does not advance
  // by itself (and the CSS drops the fade). Arrow keys step through it while
  // focus is inside. Images load when they are about to be shown.
  document.querySelectorAll("[data-cycle]").forEach(function (fig) {
    var imgs = Array.prototype.slice.call(fig.querySelectorAll(".shot-frame img"));
    var cap = fig.querySelector(".cycle-cap");
    var ctl = fig.querySelector(".cycle-ctl");
    if (imgs.length < 2 || !ctl) return;
    var prev = ctl.querySelector(".cycle-prev"), next = ctl.querySelector(".cycle-next");
    var play = ctl.querySelector(".cycle-play"), count = ctl.querySelector(".cycle-count");
    var reduce = window.matchMedia && window.matchMedia("(prefers-reduced-motion: reduce)").matches;
    var cur = 0, timer = null, userPaused = reduce, hover = false, focus = false;
    function load(i) {
      var img = imgs[i], src = img.getAttribute("data-src");
      if (src) { img.src = src; img.removeAttribute("data-src"); }
    }
    function show(i, announce) {
      cur = (i + imgs.length) % imgs.length;
      load(cur);
      load((cur + 1) % imgs.length);
      imgs.forEach(function (img, j) {
        img.classList.toggle("is-on", j === cur);
        img.setAttribute("aria-hidden", j === cur ? "false" : "true");
      });
      if (cap) {
        cap.setAttribute("aria-live", announce ? "polite" : "off");
        cap.textContent = imgs[cur].getAttribute("data-caption") || "";
      }
      count.textContent = (cur + 1) + " / " + imgs.length;
    }
    function running() { return !userPaused && !hover && !focus; }
    function update() {
      if (timer) { clearInterval(timer); timer = null; }
      if (running())
        timer = setInterval(function () { if (!document.hidden) show(cur + 1, false); }, 6000);
      play.textContent = userPaused ? "▶" : "❚❚";
      play.setAttribute("aria-label", userPaused ? "Play the slideshow" : "Pause the slideshow");
    }
    prev.addEventListener("click", function () { show(cur - 1, true); });
    next.addEventListener("click", function () { show(cur + 1, true); });
    play.addEventListener("click", function () { userPaused = !userPaused; update(); });
    fig.addEventListener("mouseenter", function () { hover = true; update(); });
    fig.addEventListener("mouseleave", function () { hover = false; update(); });
    fig.addEventListener("focusin", function () { focus = true; update(); });
    fig.addEventListener("focusout", function (e) {
      if (!fig.contains(e.relatedTarget)) { focus = false; update(); }
    });
    fig.addEventListener("keydown", function (e) {
      if (e.key === "ArrowRight") { e.preventDefault(); show(cur + 1, true); }
      else if (e.key === "ArrowLeft") { e.preventDefault(); show(cur - 1, true); }
    });
    ctl.hidden = false;
    show(0, false);
    update();
  });
})();
