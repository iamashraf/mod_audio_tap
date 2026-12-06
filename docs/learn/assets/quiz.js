// Quiz: each .q has data-correct (0-based index) and data-why. Click shows feedback at once.
(function () {
  var qs = document.querySelectorAll('.q'), done = 0, right = 0, score = document.getElementById('score');
  if (score) score.setAttribute('aria-live', 'polite');
  qs.forEach(function (q) {
    var correct = parseInt(q.dataset.correct, 10), fb = q.querySelector('.fb'), bs = q.querySelectorAll('button'), answered = false;
    q.setAttribute('role', 'group');
    q.setAttribute('aria-label', q.querySelector('p').textContent);
    fb.setAttribute('aria-live', 'polite');
    bs.forEach(function (b, i) {
      b.type = 'button';
      b.addEventListener('click', function () {
        // aria-disabled, not disabled: a disabled button would drop keyboard focus.
        if (answered) return;
        answered = true;
        bs.forEach(function (x) { x.setAttribute('aria-disabled', 'true'); });
        done++;
        if (i === correct) { b.classList.add('right'); right++; fb.textContent = 'Right. ' + q.dataset.why; }
        else { b.classList.add('wrong'); bs[correct].classList.add('right'); fb.textContent = 'Not quite. ' + q.dataset.why; }
        if (score) score.textContent = right + ' of ' + qs.length + ' right' + (done === qs.length ? '. Try again tomorrow without looking.' : ' so far.');
      });
    });
  });
})();
