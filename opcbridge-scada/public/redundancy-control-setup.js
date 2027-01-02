(function (root) {
  'use strict';
  const kinds = [['flows', 'Flows'], ['scripts', 'Automation scripts'], ['blocks', 'Automation blocks']];
  const terminal = phase => ['completed', 'cancelled'].includes(phase);
  const cancellable = phase => ['preparing', 'prepared', 'cancelling'].includes(phase);
  const phaseText = {
    preparing: 'Preparing the selected definitions on both servers…',
    prepared: 'Pausing Flow and Automation execution before committing…',
    committed: 'Installing the committed definitions and verifying both runtimes…',
    applied: 'Rechecking both servers and resuming execution…',
    cancelling: 'Cancelling preparation and restoring execution…',
    completed: 'Definitions applied and verified on both servers. Original definitions were retained for recovery.',
    cancelled: 'Preparation cancelled. Saved definitions were kept.'
  };
  function metadata(configuration) {
    const result = { ...configuration.automation }; delete result.scripts; delete result.blocks; return result;
  }
  function createDraft(catalog) {
    const peers = ['peer1', 'peer2'];
    if (peers.some(peer => !catalog.catalogs?.[peer]?.configuration || !catalog.catalogs[peer].items)) throw new Error('Both complete source collections are required.');
    const records = [];
    for (const peer of peers) {
      const source = catalog.catalogs[peer];
      for (const kind of ['scripts', 'blocks']) source.items[kind].forEach((item, position) => {
        records.push({ peer, kind, id: item.id, name: item.name || 'Unnamed Automation', position,
          content: item.content_revision, definition: source.configuration.automation[kind].find(value => value.id === item.id) });
      });
      const flows = new Map();
      for (const [section, version] of [['drafts', 'draft'], ['deployed', 'deployed']]) for (const item of source.items[section]) {
        if (!flows.has(item.id)) flows.set(item.id, { peer, kind: 'flows', id: item.id, name: item.name || 'Unnamed Flow' });
        const flow = flows.get(item.id);
        flow[version] = { content: item.content_revision, definition: source.configuration[section].find(value => value.id === item.id) };
      }
      records.push(...flows.values());
    }
    const occurrences = new Map();
    for (const record of records) {
      const key = JSON.stringify([record.kind, record.name, record.peer]); occurrences.set(key, (occurrences.get(key) || 0) + 1);
    }
    const groups = new Map(), items = [];
    for (const record of records) {
      const unambiguous = peers.every(peer => (occurrences.get(JSON.stringify([record.kind, record.name, peer])) || 0) <= 1);
      const identity = JSON.stringify(unambiguous ? [record.kind, record.name] : [record.kind, record.peer, record.id]);
      if (!groups.has(identity)) {
        const group = { key: `item-${items.length}`, kind: record.kind, name: record.name, sources: {}, included: true };
        groups.set(identity, group); items.push(group);
      }
      groups.get(identity).sources[record.peer] = record;
    }
    const automationIds = new Set(), flowIds = new Set(); let serial = 0;
    const chooseIdentical = (sources, version) => {
      const available = peers.filter(peer => sources[peer] && (!version || sources[peer][version]));
      if (!available.length) return null;
      const hashes = available.map(peer => version ? sources[peer][version].content : sources[peer].content);
      return new Set(hashes).size === 1 ? available[0] : undefined;
    };
    for (const group of items) {
      const ids = group.kind === 'flows' ? flowIds : automationIds;
      let id = Object.values(group.sources)[0].id;
      // These are logical object identities, not credentials. This also works
      // on HTTP control-network origins without crypto.randomUUID support.
      while (ids.has(id)) id = `control_merge_${Date.now().toString(36)}_${++serial}`;
      ids.add(id); group.targetId = id;
      if (group.kind === 'flows') {
        group.draft = chooseIdentical(group.sources, 'draft'); group.deployed = chooseIdentical(group.sources, 'deployed');
      } else group.selected = chooseIdentical(group.sources);
    }
    const sameSettings = JSON.stringify(metadata(catalog.catalogs.peer1.configuration)) === JSON.stringify(metadata(catalog.catalogs.peer2.configuration));
    return { peers, items, settingsPeer: sameSettings ? peers[0] : null, sameSettings, catalog, connectionMappings: [], codeReviews: [] };
  }
  function selection(draft) {
    const hasAutomation = draft.items.some(item => item.included && item.kind !== 'flows');
    if (!draft.settingsPeer && hasAutomation) throw new Error('Choose the server for Automation settings.');
    const result = { expected_revisions: Object.fromEntries(draft.peers.map(peer => [peer, draft.catalog.catalogs[peer].revision])),
      automation_settings_peer: draft.settingsPeer || draft.peers[0], scripts: [], blocks: [], flows: [] };
    for (const item of draft.items.filter(value => value.included)) {
      const source = peer => ({ peer, id: item.sources[peer].id });
      if (item.kind === 'flows') {
        if (item.draft === undefined || item.deployed === undefined) throw new Error(`Choose the saved draft and deployed version for “${item.name}”, or remove it.`);
        if (item.draft === null && item.deployed === null) throw new Error(`“${item.name}” has no selected version. Remove it from the result.`);
        result.flows.push({ target_id: item.targetId, draft: item.draft === null ? null : source(item.draft), deployed: item.deployed === null ? null : source(item.deployed) });
      } else {
        if (!item.selected) throw new Error(`Choose a server for “${item.name}”, or remove it.`);
        result[item.kind].push({ target_id: item.targetId, source: source(item.selected) });
      }
    }
    if (draft.connectionMappings?.length) result.flow_connection_mappings = draft.connectionMappings;
    if (draft.codeReviews?.length) result.code_reference_reviews = draft.codeReviews;
    result.components = draft.catalog.components || ['automation', 'flow'];
    return result;
  }
  function move(draft, key, direction) {
    const item = draft.items.find(value => value.key === key);
    if (!item || item.kind === 'flows') return;
    const ordered = draft.items.filter(value => value.kind === item.kind && value.included);
    const index = ordered.indexOf(item), neighbor = ordered[index + direction];
    if (!neighbor) return;
    const from = draft.items.indexOf(item), to = draft.items.indexOf(neighbor);
    [draft.items[from], draft.items[to]] = [draft.items[to], draft.items[from]];
  }

  async function open(options) {
    const document = root.document;
    if (document.getElementById('redundantControlSetup')) return;
    const overlay = document.createElement('div'); overlay.id = 'redundantControlSetup'; overlay.className = 'modal-overlay workspace-connection-preview';
    overlay.innerHTML = `<section class="modal workspace-tag-information control-setup" role="dialog" aria-modal="true" aria-labelledby="controlSetupTitle">
      <div class="modal-titlebar"><div class="modal-title" id="controlSetupTitle">Set up redundant Flows and Automation</div><button type="button" class="btn" data-close>Close</button></div>
      <div class="workspace-tag-information-body">
        <p>Unique and identical definitions are included. Choose versions for conflicts, or remove items to exclude them from both servers.</p>
        <p class="hint">Saved Flow drafts and deployed versions are selected separately. Combining definitions does not copy live runtime state.</p>
        <div data-content></div><div data-review-result class="hint" hidden></div>
        <div class="row-actions"><button type="button" class="btn" data-reload>Reload sources</button><button type="button" class="btn" data-review hidden>Review result</button>
          <button type="button" class="btn primary" data-apply hidden disabled>Apply to Both Servers</button><button type="button" class="btn" data-cancel hidden>Cancel preparation</button></div>
        <p data-status role="status" aria-live="polite">Reading both source collections…</p>
      </div></section>`;
    if (options.change) {
      overlay.querySelector('.modal-title').textContent = 'Save redundant control configuration';
      const paragraphs = overlay.querySelectorAll('.workspace-tag-information-body > p');
      paragraphs[0].textContent = 'Save this edit to both servers and verify the result.';
      paragraphs[1].textContent = 'Saving a Flow draft keeps its deployed definition unchanged. Deploy and Disable are separate actions.';
    }
    if (options.component) overlay.querySelector('.modal-title').textContent = 'Set up redundant ' + (options.component === 'flow' ? 'Flows' : 'Automation');
    document.body.appendChild(overlay);
    const get = selector => overlay.querySelector(selector), content = get('[data-content]'), status = get('[data-status]'), reviewResult = get('[data-review-result]');
    const close = get('[data-close]'), reload = get('[data-reload]'), review = get('[data-review]'), apply = get('[data-apply]'), cancel = get('[data-cancel]');
    let draft, names = {}, plan, busy = false, reviewed = false, available = false, dragged, lastFailure = null, startUnconfirmed = false;
    close.onclick = () => { if (!busy) { overlay.remove(); options.onClose?.(lastFailure, { pending: Boolean(pending()), startUnconfirmed }); } }; close.focus();
    const add = (parent, tag, text = '', className = '') => {
      const node = document.createElement(tag); node.textContent = text; node.className = className; parent.appendChild(node); return node;
    };
    const pending = () => plan && !terminal(plan.phase);
    const currentSelection = () => options.change
      ? { ...options.change, ...(draft.codeReviews?.length ? { code_reference_reviews: draft.codeReviews } : {}) }
      : selection(draft);
    const setBusy = value => {
      busy = value; close.disabled = reload.disabled = value;
      [...content.querySelectorAll('button,input,select'), ...reviewResult.querySelectorAll('button,input,select')].forEach(node => {
        if (value) { if (node.dataset.beforeBusyDisabled === undefined) node.dataset.beforeBusyDisabled = String(node.disabled); node.disabled = true; }
        else if (node.dataset.beforeBusyDisabled !== undefined) { node.disabled = node.dataset.beforeBusyDisabled === 'true'; delete node.dataset.beforeBusyDisabled; }
      });
      review.disabled = value; apply.disabled = value || (!pending() && !reviewed) || !available; cancel.disabled = value;
    };
    const changed = () => {
      lastFailure = null; reviewed = false; reviewResult.hidden = true; apply.disabled = true;
      status.textContent = 'Review the result before applying.';
    };
    const showPlan = () => {
      const active = pending(); review.hidden = Boolean(active) || !draft; reload.hidden = Boolean(active);
      apply.hidden = !active && !draft; apply.textContent = active ? 'Resume installation' : options.change ? 'Save to Both Servers' : 'Apply to Both Servers';
      cancel.hidden = !active || !cancellable(plan.phase); cancel.textContent = plan?.phase === 'cancelling' ? 'Finish cancelling' : 'Cancel preparation';
      if (active) {
        content.replaceChildren(); reviewResult.hidden = true;
        add(content, 'p', 'An unfinished operation is saved on the servers. Resume it, or cancel an uncommitted preparation.');
        apply.textContent = plan.phase === 'cancelling' ? 'Finish cancelling' : 'Resume installation';
      }
      setBusy(busy);
    };
    const renderChoices = () => {
      content.replaceChildren();
      if (!draft.items.length) add(content, 'p', `Neither server has ${options.component === 'automation' ? 'Automation definitions' : 'Flows'} defined. Review and apply the empty result to create new redundant items through the shared IP.`, 'hint');
      const toolbar = add(content, 'div', '', 'row-actions');
      const kind = add(toolbar, 'select'); kind.setAttribute('aria-label', 'Definition type');
      for (const [value, label] of kinds.filter(([value]) => !options.component || (options.component === 'flow' ? value === 'flows' : value !== 'flows'))) { const option = add(kind, 'option', label); option.value = value; }
      kind.value = kinds.find(([value]) => draft.items.some(item => item.kind === value))?.[0] || (options.component === 'automation' ? 'scripts' : 'flows');
      const clear = add(toolbar, 'button', 'Remove all from result', 'btn'); clear.type = 'button';
      clear.onclick = () => { if (busy) return; draft.items.forEach(item => { item.included = false; }); draft.connectionMappings = []; draft.codeReviews = []; changed(); render(); };
      const search = add(toolbar, 'input'); search.type = 'search'; search.placeholder = 'Find by name…'; search.setAttribute('aria-label', 'Find definition');
      const columns = add(content, 'div', '', 'workspace-setup-columns workspace-target-layout');
      const left = add(columns, 'section'), right = add(columns, 'section');
      add(left, 'h3', 'Available on both servers'); add(right, 'h3', 'Result for both servers');
      add(left, 'p', 'Drag into the result, or use Add.', 'hint');
      const orderHint = add(right, 'p', '', 'hint');
      const sourceList = add(left, 'div', '', 'control-merge-list'), resultList = add(right, 'div', '', 'control-merge-list');
      const sourcePager = add(left, 'div', '', 'row-actions'), resultPager = add(right, 'div', '', 'row-actions');
      let sourcePage = 0, resultPage = 0; const pageSize = 50;
      const title = peer => names[peer] || (peer === 'peer1' ? 'First server' : 'Second server');
      const button = (parent, label, callback, key) => {
        const node = add(parent, 'button', label, 'btn'); node.type = 'button'; node.onclick = callback;
        if (key) node.dataset.focus = key; return node;
      };
      const update = callback => {
        if (busy) return;
        const focus = document.activeElement?.dataset.focus; callback(); draft.connectionMappings = []; draft.codeReviews = []; changed(); render();
        if (focus) [...content.querySelectorAll('[data-focus]')].find(node => node.dataset.focus === focus)?.focus({ preventScroll: true });
      };
      const choose = (item, peer) => update(() => {
        item.included = true;
        if (item.kind === 'flows') { item.draft = item.sources[peer].draft ? peer : null; item.deployed = item.sources[peer].deployed ? peer : null; }
        else item.selected = peer;
      });
      const selector = (parent, item, version) => {
        const label = add(parent, 'label', version ? (version === 'draft' ? 'Saved draft' : 'Deployed version') : 'Definition from');
        const select = add(label, 'select'); select.setAttribute('aria-label', `${version || 'Definition'} for ${item.name}`); select.dataset.focus = `${item.key}-${version || 'selected'}`;
        const prompt = add(select, 'option', 'Choose server…'); prompt.value = '';
        if (version) { const none = add(select, 'option', 'None'); none.value = '__none__'; }
        for (const peer of draft.peers.filter(peer => item.sources[peer] && (!version || item.sources[peer][version]))) {
          const option = add(select, 'option', title(peer)); option.value = peer;
        }
        const selected = version ? item[version] : item.selected; select.value = selected === null ? '__none__' : selected || '';
        select.onchange = () => update(() => { const value = select.value === '__none__' ? null : select.value || undefined; if (version) item[version] = value; else item.selected = value; });
      };
      const pager = (parent, page, count, change) => {
        parent.replaceChildren(); if (count <= pageSize) return;
        const previous = button(parent, 'Previous', () => change(page - 1)); previous.disabled = page === 0;
        add(parent, 'span', `${page * pageSize + 1}–${Math.min((page + 1) * pageSize, count)} of ${count}`, 'hint');
        const next = button(parent, 'Next', () => change(page + 1)); next.disabled = (page + 1) * pageSize >= count;
      };
      const render = () => {
        sourceList.replaceChildren(); resultList.replaceChildren();
        const term = search.value.toLocaleLowerCase(), visible = draft.items.filter(item => item.kind === kind.value && item.name.toLocaleLowerCase().includes(term));
        const sources = visible.flatMap(item => draft.peers.filter(peer => item.sources[peer]).map(peer => ({ item, peer })))
          .sort((a, b) => a.item.name.localeCompare(b.item.name, undefined, { numeric: true }) || title(a.peer).localeCompare(title(b.peer)));
        const selected = visible.filter(item => item.included); if (kind.value === 'flows') selected.sort((a, b) => a.name.localeCompare(b.name, undefined, { numeric: true }));
        sourcePage = Math.min(sourcePage, Math.max(0, Math.ceil(sources.length / pageSize) - 1));
        resultPage = Math.min(resultPage, Math.max(0, Math.ceil(selected.length / pageSize) - 1));
        orderHint.textContent = kind.value === 'flows' ? 'Select saved drafts and deployments independently.' : (term ? 'Clear search to change execution order.' : 'Execution order is preserved. Use Move up or Move down to change it.');
        for (const { item, peer } of sources.slice(sourcePage * pageSize, (sourcePage + 1) * pageSize)) {
          const row = add(sourceList, 'div', '', 'control-merge-row'); const source = item.sources[peer];
          add(row, 'strong', `${item.name} (${title(peer)})`);
          const info = item.kind === 'flows' ? [source.draft && 'Saved draft', source.deployed && 'Deployed version'].filter(Boolean).join(' · ') : `Original position ${source.position + 1}${source.definition?.enabled ? '' : ' · Disabled'}`;
          add(row, 'span', info, 'hint'); button(row, 'Add', () => choose(item, peer), `${item.key}-${peer}-add`);
          const details = add(row, 'details'); add(details, 'summary', 'View definition');
          details.ontoggle = () => { if (details.open && !details.querySelector('pre')) add(details, 'pre', JSON.stringify(item.kind === 'flows' ? { draft: source.draft?.definition || null, deployed: source.deployed?.definition || null } : source.definition, null, 2), 'control-definition'); };
          row.draggable = true; row.ondragstart = event => { if (busy) { event.preventDefault(); return; } dragged = { item, peer }; event.dataTransfer.setData('text/plain', item.name); event.dataTransfer.effectAllowed = 'copy'; };
          row.ondragend = () => { dragged = null; };
        }
        for (const item of selected.slice(resultPage * pageSize, (resultPage + 1) * pageSize)) {
          const row = add(resultList, 'div', '', 'control-merge-row'); add(row, 'strong', item.name);
          const versions = add(row, 'div', '', 'control-version-fields');
          if (item.kind === 'flows') { selector(versions, item, 'draft'); selector(versions, item, 'deployed'); }
          else {
            selector(versions, item);
            const ordered = draft.items.filter(value => value.kind === item.kind && value.included), position = ordered.indexOf(item);
            add(row, 'span', `Execution position ${position + 1}`, 'hint');
            for (const [direction, label] of [[-1, 'Move up'], [1, 'Move down']]) {
              const control = button(row, label, () => update(() => { move(draft, item.key, direction); resultPage = Math.floor((position + direction) / pageSize); }), `${item.key}-${direction}`);
              control.disabled = Boolean(term) || !ordered[position + direction];
            }
          }
          button(row, 'Remove', () => update(() => { item.included = false; }), `${item.key}-remove`);
          row.draggable = true; row.ondragstart = event => { if (busy) { event.preventDefault(); return; } dragged = { item, remove: true }; event.dataTransfer.setData('text/plain', item.name); event.dataTransfer.effectAllowed = 'move'; };
          row.ondragend = () => { dragged = null; };
        }
        if (!sources.length) add(sourceList, 'p', 'No matching definitions.', 'hint');
        if (!selected.length) add(resultList, 'p', term ? 'No matching definitions included.' : 'The result is empty. Review and apply it to use no existing definitions.', 'hint');
        pager(sourcePager, sourcePage, sources.length, page => { sourcePage = page; render(); });
        pager(resultPager, resultPage, selected.length, page => { resultPage = page; render(); });
      };
      for (const [element, removing] of [[sourceList, true], [resultList, false]]) {
        element.ondragover = event => { if (!busy && dragged && (removing ? dragged.remove : !dragged.remove)) event.preventDefault(); };
        element.ondrop = event => { event.preventDefault(); if (busy || !dragged) return; const value = dragged; dragged = null; if (removing && value.remove) update(() => { value.item.included = false; }); else if (!removing && value.peer) choose(value.item, value.peer); };
      }
      if (!draft.sameSettings) {
        const settings = add(content, 'label', 'Automation settings from '), select = add(settings, 'select'); select.setAttribute('aria-label', 'Automation settings source');
        add(select, 'option', 'Choose server…').value = '';
        for (const peer of draft.peers) add(select, 'option', title(peer)).value = peer;
        select.value = draft.settingsPeer || ''; select.onchange = () => { draft.settingsPeer = select.value || null; draft.codeReviews = []; changed(); };
        const details = add(content, 'details'); add(details, 'summary', 'View Automation settings');
        for (const peer of draft.peers) { add(details, 'strong', title(peer)); add(details, 'pre', JSON.stringify(metadata(draft.catalog.catalogs[peer].configuration), null, 2), 'control-definition'); }
      }
      search.oninput = kind.onchange = () => { sourcePage = resultPage = 0; render(); };
      render();
    };
    async function load() {
      reviewed = false; reviewResult.hidden = true;
      lastFailure = null;
      setBusy(true); status.textContent = 'Reading both source collections…';
      try {
        const catalog = await options.apiGet('/api/redundancy/control-preview' + ((options.component || options.change?.component) ? '?component=' + encodeURIComponent(options.component || options.change.component) : ''), { timeoutMs: 45000 });
        if (options.change && catalog.plan && !terminal(catalog.plan.phase)) throw new Error('Finish the pending control operation in Redundancy setup before saving this edit. Your editor changes have been kept.');
        names = catalog.node_names || names; plan = catalog.plan; available = catalog.apply_available === true;
        draft = pending() ? null : options.change ? { codeReviews: [] } : createDraft(catalog); reviewed = false; reviewResult.hidden = true;
        if (draft && options.change) {
          content.replaceChildren();
          add(content, 'p', `${options.change.component === 'flow' ? 'Flow' : 'Automation'}: ${options.change.action.replaceAll('_', ' ')}. Review the result, then save it to both servers.`);
        } else if (draft) renderChoices(); showPlan();
        status.textContent = pending() ? `${phaseText[plan.phase] || 'An operation is pending.'} Resume the saved operation below.` : 'Choose the result, then review it before applying.';
        if (!available) status.textContent = 'Update the redundancy services on both servers before applying these definitions.';
      } catch (error) { lastFailure = error; status.textContent = error.message; }
      finally { setBusy(false); }
    }
    async function run(body) {
      if (busy || !available) return;
      let operation = body.operation_id || null;
      lastFailure = null; startUnconfirmed = !operation;
      setBusy(true); status.textContent = body.action === 'cancel' ? phaseText.cancelling : 'Starting the saved control operation…';
      try {
        let response = await options.apiPostJson('/api/redundancy/control-apply', body, { timeoutMs: 620000 });
        plan = response.plan;
        if (!plan?.operation_id || !phaseText[plan.phase]) throw new Error('The server returned an incomplete operation status.');
        operation = plan.operation_id; startUnconfirmed = false;
        while (!terminal(plan.phase)) {
          showPlan(); status.textContent = `${phaseText[plan.phase] || 'Applying…'} Keep this window open.`;
          response = await options.apiPostJson('/api/redundancy/control-apply', { action: 'step', operation_id: operation }, { timeoutMs: 620000 });
          plan = response.plan;
          if (plan?.operation_id !== operation || !phaseText[plan.phase]) throw new Error('The saved operation status could not be confirmed.');
        }
        content.replaceChildren(); draft = null; reviewed = false; reviewResult.hidden = true; showPlan();
        status.textContent = plan.phase === 'completed' && options.component ? `${options.component === 'flow' ? 'Flow' : 'Automation'} redundancy is set up. Create or edit items through the shared IP. Original definitions were retained for recovery.` : phaseText[plan.phase]; reload.textContent = 'Choose definitions again'; if (options.change) overlay.remove();
        options.onComplete?.(plan);
        if (options.change) reload.hidden = true;
      } catch (error) {
        lastFailure = error;
        try {
          const state = await options.apiGet('/api/redundancy/control-apply', { timeoutMs: 30000 });
          if (state.plan && (!options.change || (operation && state.plan.operation_id === operation)) && (!terminal(state.plan.phase) || state.plan.operation_id === operation)) plan = state.plan;
          if (!operation && (!state.plan || terminal(state.plan.phase)) && error.status >= 400 && error.status < 500) startUnconfirmed = false;
        } catch { /* Retain the known operation; reopening can recover it from the servers. */ }
        reviewed = false; showPlan();
        status.textContent = `${error.message}${pending() ? ' The operation is saved. Retry below or cancel an uncommitted preparation.' : options.change ? ' The save was not confirmed. Check Redundancy setup for a pending operation before retrying.' : ' Reload sources before trying again.'}`;
      } finally { setBusy(false); }
    }
    review.onclick = async () => {
      if (!draft || busy) return;
      lastFailure = null;
      try {
        const selected = currentSelection(); setBusy(true);
        const preview = await options.apiPostJson('/api/redundancy/control-preview', options.change ? { change: selected } : selected, { timeoutMs: 60000 });
        const referenceIssues = preview.reference_report?.issues || [];
        if (referenceIssues.length) {
          const describe = issue => `${issue.name || 'Flow'}: ${['manual_code_review', 'runtime_reference_review'].includes(issue.problem) ? 'code references need review' : issue.problem.replaceAll('_', ' ')}${issue.tag ? ' — ' + issue.tag : ''}`;
          lastFailure = new Error(`Reference review required: ${referenceIssues.slice(0, 3).map(describe).join('; ')}${referenceIssues.length > 3 ? '; additional issues are listed in the dialog' : ''}`);
          lastFailure.code = 'reference_review_required'; lastFailure.referenceIssues = referenceIssues;
          reviewResult.replaceChildren();
          add(reviewResult, 'p', 'Reference review required before applying:');
          const list = add(reviewResult, 'ul');
          const shownCodeReviews = new Set();
          for (const issue of referenceIssues) {
            const row = add(list, 'li');
            add(row, 'span', `${issue.name} (${issue.section === 'drafts' ? 'saved draft' : issue.section === 'deployed' ? 'deployed version' : issue.section}): ${['manual_code_review', 'runtime_reference_review'].includes(issue.problem) ? 'Code references require manual review.' : issue.problem.replaceAll('_', ' ') + (issue.tag ? ' — ' + issue.tag : '')}`);
            if (['manual_code_review', 'runtime_reference_review'].includes(issue.problem)) {
              const acknowledgement = {section: issue.section, item_id: issue.item_id, location: issue.location, source_revision: issue.source_revision, workspace_revision: issue.workspace_revision};
              const key = JSON.stringify(acknowledgement);
              if (!shownCodeReviews.has(key)) {
                shownCodeReviews.add(key);
                const item = preview.candidate?.configuration?.automation?.[issue.section]?.find(value => value.id === issue.item_id);
                const details = add(row, 'details'); add(details, 'summary', 'Review selected code');
                add(details, 'pre', item?.[issue.location] || '', 'control-definition');
                const label = add(row, 'label', '', 'control-code-review');
                const checkbox = add(label, 'input'); checkbox.type = 'checkbox';
                add(label, 'span', 'I reviewed this code’s connection and tag references for the merged Workspace.');
                checkbox.checked = (draft.codeReviews || []).some(value => JSON.stringify(value) === key);
                checkbox.onchange = () => {
                  if (busy) return;
                  draft.codeReviews = (draft.codeReviews || []).filter(value => JSON.stringify(value) !== key);
                  if (checkbox.checked) draft.codeReviews.push(acknowledgement);
                  reviewed = false; apply.disabled = true;
                  status.textContent = 'Code review recorded for this version. Click Review result to check the complete result.';
                };
              }
            }
            if (!options.change && ['drafts', 'deployed'].includes(issue.section) && issue.connection !== undefined) {
              const label = add(row, 'label', 'Use connection');
              const select = add(label, 'select');
              const prompt = add(select, 'option', 'Choose connection…'); prompt.value = '';
              for (const connection of preview.connection_choices || []) {
                const option = add(select, 'option', `${connection.name} (${connection.driver})`); option.value = connection.id;
              }
              const existing = draft.connectionMappings?.find(value => value.section === issue.section && value.item_id === issue.item_id && value.node_id === issue.location);
              select.value = existing?.connection_id || '';
              select.onchange = () => {
                if (busy) return;
                draft.connectionMappings = (draft.connectionMappings || []).filter(value => !(value.section === issue.section && value.item_id === issue.item_id && value.node_id === issue.location));
                if (select.value) draft.connectionMappings.push({section: issue.section, item_id: issue.item_id, node_id: issue.location, connection_id: select.value});
                reviewed = false; apply.disabled = true;
                status.textContent = 'Connection choice saved for this result. Click Review result to validate it.';
              };
            }
          }
          reviewResult.hidden = false; reviewed = false;
          status.textContent = 'Resolve the listed references and review any dynamic code, then click Review result again. Known missing code references must be corrected in their source.';
          return;
        }
        const excluded = draft.items?.filter(item => !item.included).length || 0;
        const result = options.change ? preview.candidate?.configuration : null;
        reviewResult.textContent = options.component === 'flow' && !options.change
          ? `Result for both servers: ${selected.flows.length} Flows, ${selected.flows.filter(item => item.draft).length} saved drafts and ${selected.flows.filter(item => item.deployed).length} deployed versions. ${excluded} excluded. Local Automation is unchanged.`
          : options.component === 'automation' && !options.change
          ? `Result for both servers: ${selected.scripts.length} scripts and ${selected.blocks.length} blocks. ${excluded} excluded. Local Flows are unchanged.`
          : options.change
          ? `Result for both servers: ${result?.automation?.scripts?.length || 0} scripts, ${result?.automation?.blocks?.length || 0} blocks, ${result?.drafts?.length || 0} saved Flow drafts and ${result?.deployed?.length || 0} deployed Flows. ${options.change.action === 'save_draft' ? 'The deployed Flow remains unchanged.' : 'The selected edit will be applied to both servers.'}`
          : `Result for both servers: ${selected.scripts.length} scripts, ${selected.blocks.length} blocks, ${selected.flows.length} Flows; ${selected.flows.filter(item => item.draft).length} saved drafts and ${selected.flows.filter(item => item.deployed).length} deployed versions. ${excluded} excluded. Both existing collections will be replaced with this result.`;
        if (selected.flow_connection_mappings?.length) {
          const replacements = add(reviewResult, 'ul');
          for (const mapping of selected.flow_connection_mappings) {
            const flow = preview.candidate?.configuration?.[mapping.section]?.find(item => item.id === mapping.item_id);
            const node = flow?.nodes?.find(item => item.id === mapping.node_id);
            const connection = preview.connection_choices?.find(item => item.id === mapping.connection_id);
            add(replacements, 'li', `${flow?.name || 'Flow'} (${mapping.section === 'drafts' ? 'saved draft' : 'deployed version'}) — ${node?.config?.tag_name || node?.config?.topic || 'Connection'} → ${connection?.name || 'Selected connection'}`);
          }
        }
        if (preview.reference_report?.reviewed_code?.length) {
          const list = add(reviewResult, 'ul');
          const shown = new Set();
          for (const issue of preview.reference_report.reviewed_code) {
            const key = JSON.stringify([issue.section, issue.item_id, issue.location]);
            if (!shown.has(key)) { add(list, 'li', `${issue.name} (${issue.location === 'setup_source' ? 'setup' : issue.location === 'loop_source' ? 'loop' : 'script'}): code references manually reviewed.`); shown.add(key); }
          }
        }
        reviewResult.hidden = false; reviewed = true;
        status.textContent = 'Review complete. Apply will pause execution, install the selected definitions and verify both servers before resuming.';
      } catch (error) { lastFailure = error; reviewed = false; status.textContent = error.message; }
      finally { setBusy(false); }
    };
    apply.onclick = () => {
      if (pending()) void run({ action: 'step', operation_id: plan.operation_id });
      else if (reviewed && draft) void run(options.change ? { action: 'edit', change: currentSelection() } : { action: 'begin', selection: currentSelection() });
    };
    cancel.onclick = () => { if (pending() && cancellable(plan.phase)) void run({ action: 'cancel', operation_id: plan.operation_id }); };
    reload.onclick = () => { if (!busy && !pending()) void load(); };
    await load();
    if (options.change && draft && !pending()) {
      await review.onclick();
      if (reviewed) await run({ action: 'edit', change: currentSelection() });
    }
  }
  function edit(options, change) {
    return new Promise((resolve, reject) => {
      if (root.document.getElementById('redundantControlSetup')) { reject(new Error('Finish the open control operation before saving another edit.')); return; }
      let completed = false;
      open({ ...options, change,
        onComplete: plan => {
          if (plan.phase !== 'completed') { reject(new Error('Save preparation was cancelled. Your editor changes have been kept.')); return; }
          completed = true; resolve(plan);
        },
        onClose: (failure, state) => {
          if (completed) return;
          const message = failure?.message ? `Save failed: ${failure.message}` : 'Save was not completed.';
          const error = new Error(`${message} Your editor changes have been kept.${state.pending || state.startUnconfirmed ? ' Check Redundancy setup for a pending operation before retrying.' : ''}`);
          if (failure) { error.cause = failure; error.status = failure.status; }
          reject(error);
        }
      }).catch(reject);
    });
  }
  root.RedundantControlSetup = { createDraft, selection, move, open, edit };
})(typeof window === 'object' ? window : globalThis);
