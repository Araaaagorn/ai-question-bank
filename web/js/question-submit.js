/* 新题、改题建议、重提和教师修改后通过共用题目编辑器。只有首次新题可选教师。 */
const QuestionSubmitPage = (() => {
  const $ = (id) => document.getElementById(id);
  let editor = null;
  let currentType;
  let duplicatePanel;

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
    clearDuplicates();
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

  function clearDuplicates() {
    if (!duplicatePanel || duplicatePanel.classList.contains('hidden')) return;
    duplicatePanel.classList.add('hidden');
    duplicatePanel.innerHTML = '';
    if (editor) {
      editor.confirmation = null;
      $('questionSubmitBtn').disabled = false;
    }
  }

  function editDuplicate() {
    if (!editor || !active(editor)) return;
    clearDuplicates();
    $('qsContent').focus();
  }

  /* 两种查重策略均展示可见候选。一次性凭据只保留在本轮编辑器内存中，
   * 不放入 DOM、URL 或本地存储。修改内容须重新查重。 */
  function showDuplicates(state, payload, error) {
    const safety = error.details?.safety;
    const warn = error.code === 'DUPLICATE_WARNING';
    if (!warn && error.code !== 'DUPLICATE_BLOCKED') return false;
    if (warn && !safety?.confirmation) return false;
    const candidates = (Array.isArray(safety?.candidates) ? safety.candidates : [])
      .filter(q => Number.isSafeInteger(q.question_id) && q.question_id > 0)
      .sort((a, b) => b.score - a.score)
      .map(q => {
        const score = Number.isFinite(q.score) ? ' · 相似度 ' + Math.round(q.score * 100) + '%' : '';
        const text = Array.from(String(q.content || ''));
        const preview = escapeHtml(text.slice(0, 140).join('') + (text.length > 140 ? '…' : ''));
        return `<p class="submission-hint"><a href="#chat/${q.question_id}" target="_blank" rel="noopener">题目 #${q.question_id}</a>${score}　${preview}</p>`;
      }).join('');
    if (!duplicatePanel) {
      duplicatePanel = document.createElement('section');
      duplicatePanel.id = 'qsDuplicatePanel';
      duplicatePanel.className = 'question-detail submission-context';
      duplicatePanel.setAttribute('role', 'alert');
      $('questionSubmitForm').appendChild(duplicatePanel);
    }
    state.confirmation = warn ? { token: safety.confirmation, snapshot: JSON.stringify(payload) } : null;
    duplicatePanel.innerHTML = `
      <strong>${warn ? '发现相似题目，请核对后再提交' : '教师已禁止重复投稿，请修改后重试'}</strong>
      ${candidates}
      <p class="submission-hint">${warn ? '本次尚未提交。确认在 5 分钟内有效，修改后需重新查重。' : '本次没有保存稿件。可打开上方题目查看详情。'}</p>
      <div class="q-card-actions">
        <button type="button" class="btn btn-secondary" onclick="QuestionSubmitPage.editDuplicate()">返回修改</button>
        ${warn ? '<button id="qsConfirmDuplicate" type="button" class="btn btn-primary" onclick="QuestionSubmitPage.confirmDuplicate()">确认继续投稿</button>' : ''}
      </div>`;
    duplicatePanel.classList.remove('hidden');
    $('questionSubmitCancelBtn').disabled = false;
    duplicatePanel.scrollIntoView?.({ block: 'nearest' });
    return true;
  }

  async function submit(confirming = false) {
    const btn = $('questionSubmitBtn');
    const state = editor;
    if (!state || !active(state)) return;
    const confirmation = confirming === true ? state.confirmation : null;
    if (confirming === true ? !confirmation : btn.disabled) return;
    clearDuplicates();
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
        if (submission) payload.attempt = submission.attempt;
        if (confirmation) {
          if (confirmation.snapshot !== JSON.stringify(payload)) {
            throw new Error('内容已经修改，请重新提交并查重。');
          }
          payload.duplicate_confirmation = confirmation.token;
        }
        try {
          result = submission ? await API.resubmit(submission.id, payload) : await API.createSubmission(payload);
        } catch (error) {
          if (active(state) && showDuplicates(state, payload, error)) return;
          throw error;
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
    clearDuplicates();
    if (editor?.submission) {
      $('page-question-submit').classList.add('hidden');
      $('page-review').classList.remove('hidden');
    } else {
      navigate('#questions');
    }
    editor = null;
  }

  function bindEvents() {
    $('questionSubmitForm').addEventListener('input', clearDuplicates);
    document.querySelectorAll('input[name="qsType"]').forEach((el) => {
      el.addEventListener('change', (e) => setType(e.target.value));
    });
    $('questionSubmitBtn').addEventListener('click', submit);
    $('questionSubmitCancelBtn').addEventListener('click', cancel);
  }

  if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', bindEvents);
  else bindEvents();

  return { show, submit, addOption, editDuplicate, confirmDuplicate: () => submit(true),
           create: () => navigate('#question-submit') };
})();
