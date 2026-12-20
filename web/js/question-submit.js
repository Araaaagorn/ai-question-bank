/* 新题、改题建议、重提和教师修改后通过共用题目编辑器。只有首次新题可选教师。 */
const QuestionSubmitPage = (() => {
  const $ = (id) => document.getElementById(id);
  let editor = null;
  let currentType;

  function active(state) {
    return state === editor && state.token === API.getToken() &&
      !$('page-question-submit').classList.contains('hidden');
  }

  async function show({ targetId, submission, comment = '' } = {}) {
    const teacher = API.getUser()?.role === 'teacher';
    if (!API.getToken()) return navigate('#login');
    if (submission) {
      if (teacher ? !ReviewPage.canReview(submission) || submission.moderation_status
        : API.getUser()?.role !== 'student' || submission.status !== 'rejected') return;
      targetId = submission.target_question_id;
    } else if (API.getUser()?.role !== 'student') {
      return navigate('#questions');
    }
    const state = editor = { targetId, submission, teacher, token: API.getToken() };
    $('navbar').classList.remove('hidden');
    for (const page of ['login', 'register', 'questions', 'chat', 'review']) {
      $('page-' + page).classList.add('hidden');
    }
    $('page-question-submit').classList.remove('hidden');
    $('questionSubmitForm').classList.add('hidden');
    $('questionSubmitError').classList.add('hidden');
    $('questionSubmitMsg').classList.add('hidden');
    $('questionSubmitTitle').textContent = teacher ? '修改后通过' : submission ? '修改并重新投稿'
      : targetId ? '建议修改原题' : '投稿新题目';
    const pickTeacher = !submission && !targetId;
    $('qsTeacherGroup').classList.toggle('hidden', !pickTeacher);
    $('qsCommentGroup').classList.toggle('hidden', !teacher);
    $('qsComment').value = comment;
    $('qsContext').classList.toggle('hidden', pickTeacher);
    $('questionSubmitBtn').disabled = true;
    $('questionSubmitCancelBtn').disabled = false;
    try {
      let description = '';
      let original;
      if (pickTeacher) {
        const { teachers } = await API.submissionTeachers();
        if (!active(state)) return;
        $('qsTeacher').innerHTML = '<option value="">公共队列 · 教师人工审核</option>' +
          teachers.map((t) => {
            if (!Number.isSafeInteger(t.id) || t.id <= 0) return '';
            const label = !t.allow_submission ? '已关闭' : t.require_review ? '人工审核' : '符合条件时自动通过';
            return `<option value="${t.id}"${t.allow_submission ? '' : ' disabled'}>` +
              `${escapeHtml(t.display_name || t.username)} #${t.id} · ${label}</option>`;
          }).join('');
        $('qsTeacher').value = '';
      }
      if (submission) {
        description = ReviewPage.summary(submission);
      }
      if (targetId && !teacher) {
        /* 重提时以当前原题重新为基准，保留上次建议方便学生核对后编辑。 */
        const result = await API.submissionTarget(targetId);
        if (!active(state)) return;
        original = result.question;
        if (!Number.isSafeInteger(original.version) || original.version < 1) {
          throw new Error('无法确认原题版本，请刷新后重试。');
        }
        state.baseVersion = original.version;
        description += `<strong>原题 #${targetId} · 当前版本 v${original.version}</strong>`;
        if (submission && submission.base_question_version !== original.version) {
          description += '<p class="form-hint is-error">原题已更新。下方保留了上次建议，请结合当前版本修改后再提交。</p>';
        }
        description += ReviewPage.comparison(original, submission);
      }
      if (teacher) description += ReviewPage.comparison(submission.base_question, submission);
      $('qsContext').innerHTML = description;
      fillForm(submission || original || {});
      $('questionSubmitForm').classList.remove('hidden');
      $('questionSubmitBtn').textContent = teacher ? '修改并通过' : submission ? '重新投稿' : '提交';
      $('questionSubmitBtn').disabled = false;
    } catch (e) {
      if (active(state)) showError('加载失败，' + ReviewPage.errorMessage(e));
    }
  }

  function fillForm(q) {
    $('qsContent').value = q.content || '';
    $('qsAnalysis').value = q.analysis || '';
    $('qsAnswer').value = q.answer || '';
    $('qsKnowledge').value = (q.knowledge_points || []).join('，');
    $('qsOptionsContainer').innerHTML = '';
    (q.options || []).forEach((o) => addOption(o.label, o.text));
    setType(q.type || 'single_choice');
  }

  function setType(type) {
    currentType = type;
    document.querySelectorAll('input[name="qsType"]').forEach((el) => {
      el.checked = el.value === type;
    });
    $('qsOptionsSection').classList.toggle('hidden', type !== 'single_choice');
    if (type === 'single_choice' && !$('qsOptionsContainer').children.length) addOption('A', '');
  }

  function addOption(label, text) {
    const div = document.createElement('div');
    div.className = 'q-option-row';
    div.innerHTML = `<input type="text" class="q-opt-label-input" aria-label="选项标号" placeholder="标号" value="${escapeHtml(label)}" />
      <input type="text" class="q-opt-text-input" aria-label="选项内容" placeholder="选项文本" value="${escapeHtml(text)}" />
      <button type="button" class="btn btn-sm btn-danger" aria-label="删除选项" onclick="this.parentElement.remove()">×</button>`;
    $('qsOptionsContainer').appendChild(div);
  }

  function collectPayload() {
    const options = [];
    if (currentType === 'single_choice') {
      document.querySelectorAll('#qsOptionsContainer .q-option-row').forEach((row) => {
        const label = row.querySelector('.q-opt-label-input').value.trim();
        const text = row.querySelector('.q-opt-text-input').value.trim();
        if (!label || !text) throw new Error('请补全或删除空选项。');
        options.push({ label, text });
      });
    }
    return {
      content: $('qsContent').value.trim(),
      analysis: $('qsAnalysis').value.trim(),
      answer: $('qsAnswer').value.trim(),
      type: currentType,
      options,
      knowledge_points: $('qsKnowledge').value.split(/[,，]/).map((s) => s.trim()).filter(Boolean)
    };
  }

  function showError(text) {
    $('questionSubmitError').textContent = text;
    $('questionSubmitError').classList.remove('hidden');
    $('questionSubmitError').scrollIntoView?.({ block: 'nearest' });
  }

  async function submit() {
    const btn = $('questionSubmitBtn');
    const state = editor;
    if (!state || !active(state) || btn.disabled) return;
    const { submission, teacher, targetId, baseVersion } = state;
    btn.disabled = true;
    $('questionSubmitCancelBtn').disabled = true;
    $('questionSubmitError').classList.add('hidden');
    try {
      const payload = collectPayload();
      let result;
      if (teacher) {
        const comment = $('qsComment').value.trim();
        if (Array.from(comment).length > 1000) throw new Error('审核意见限 1000 字。');
        result = await API.reviewSubmission(submission.id, {
          action: 'approve', attempt: submission.attempt, question: payload, comment
        });
      } else {
        if (targetId) {
          payload.base_question_version = baseVersion;
          if (!submission) payload.target_question_id = targetId;
        } else if (!submission && $('qsTeacher').value) {
          payload.target_teacher_id = Number($('qsTeacher').value);
        }
        const send = () => submission
          ? API.resubmit(submission.id, { ...payload, attempt: submission.attempt })
          : API.createSubmission(payload);
        try { result = await send(); }
        catch (error) {
          const safety = error.details?.safety;
          if (error.code !== 'DUPLICATE_WARNING' || !safety?.confirmation || !active(state)) throw error;
          const candidates = (safety.candidates || []).map(q => `#${q.question_id} ${q.content}`).join('\n');
          if (!window.confirm('发现相似题目：\n' + candidates + '\n仍要提交本次内容吗？')) throw new Error('已取消提交，可修改内容后重试。');
          payload.duplicate_confirmation = safety.confirmation;
          result = await send();
        }
      }
      if (!active(state)) return;
      const s = result.submission;
      const label = s.status === 'approved' ? '已通过并入库' : s.status === 'rejected' ? '已驳回'
        : s.moderation_status === 'pending' ? '等待内容复核' : '等待教师审核';
      const back = teacher ? '#review' : '#submissions';
      $('questionSubmitMsg').innerHTML = `<strong>投稿 #${Number(s.id)} · ${label}</strong>
        ${ReviewPage.summary(s)}
        <div class="q-card-actions">
          <a class="btn btn-secondary" href="${back}">${teacher ? '返回审核队列' : '我的投稿'}</a>
          ${teacher ? '' : '<button class="btn btn-primary" onclick="QuestionSubmitPage.create()">继续投稿</button>'}
        </div>`;
      $('questionSubmitForm').classList.add('hidden');
      $('questionSubmitMsg').classList.remove('hidden');
      $('questionSubmitMsg').scrollIntoView?.({ block: 'nearest' });
      editor = null;
    } catch (e) {
      if (active(state)) {
        showError('提交失败，' + ReviewPage.errorMessage(e));
        btn.disabled = false;
        $('questionSubmitCancelBtn').disabled = false;
      }
    }
  }

  function cancel() {
    if (editor?.submission) {
      $('page-question-submit').classList.add('hidden');
      $('page-review').classList.remove('hidden');
    } else {
      navigate('#questions');
    }
    editor = null;
  }

  function bindEvents() {
    document.querySelectorAll('input[name="qsType"]').forEach((el) => {
      el.addEventListener('change', (e) => setType(e.target.value));
    });
    $('questionSubmitBtn').addEventListener('click', submit);
    $('questionSubmitCancelBtn').addEventListener('click', cancel);
  }

  if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', bindEvents);
  else bindEvents();

  return { show, submit, addOption, create: () => navigate('#question-submit') };
})();
