VALUES
    ('index', 'automation_active_bot', 'automations', 'CREATE INDEX automation_active_bot ON automations(bot_id,id DESC) WHERE status=''active'''),
    ('index', 'automation_bot', 'automations', 'CREATE INDEX automation_bot ON automations(bot_id,id DESC)'),
    ('index', 'automation_due', 'automations', 'CREATE INDEX automation_due ON automations(next_run_at) WHERE status=''active'' AND next_run_at IS NOT NULL'),
    ('index', 'automation_source', 'automations', 'CREATE INDEX automation_source ON automations(json_extract(definition,''$.source''))
  WHERE status=''active'' AND kind=''trigger'''),
    ('index', 'bot_setup_operation', 'journal', 'CREATE UNIQUE INDEX bot_setup_operation ON journal(operation_id) WHERE kind=''bot_setup_updated'''),
    ('index', 'channel_delivery_due', 'channel_deliveries', 'CREATE INDEX channel_delivery_due ON channel_deliveries(next_attempt) WHERE state IN (''pending'',''unknown'')'),
    ('index', 'channel_messages_scope', 'channel_messages', 'CREATE INDEX channel_messages_scope ON channel_messages(scope_key,message_id DESC)'),
    ('index', 'compactions_bot', 'conversation_compactions', 'CREATE INDEX compactions_bot ON conversation_compactions(bot_id,id DESC)'),
    ('index', 'conversation_model_repairs', 'conversation_model_failures', 'CREATE UNIQUE INDEX conversation_model_repairs ON conversation_model_failures(message_id) WHERE repair_attempt_id IS NOT NULL'),
    ('index', 'conversation_turns_running', 'conversation_turns', 'CREATE INDEX conversation_turns_running ON conversation_turns(message_id) WHERE status=''running'''),
    ('index', 'fulfilled_secret', 'protected_inputs', 'CREATE UNIQUE INDEX fulfilled_secret ON protected_inputs(name) WHERE status=''fulfilled'''),
    ('index', 'git_events_repo', 'git_webhook_events', 'CREATE INDEX git_events_repo ON git_webhook_events(host,repo)'),
    ('index', 'git_pr_history', 'git_pr_operations', 'CREATE INDEX git_pr_history ON git_pr_operations(task_id,host,base_repo,base_ref,head_repo,head_ref)'),
    ('index', 'git_pr_watches_by_task', 'git_pr_watches', 'CREATE INDEX git_pr_watches_by_task ON git_pr_watches(task_id)'),
    ('index', 'inbox_decisions_by_bot', 'inbox_decisions', 'CREATE INDEX inbox_decisions_by_bot ON inbox_decisions(bot_id,id)'),
    ('index', 'journal_bot', 'journal', 'CREATE INDEX journal_bot ON journal(conversation_bot_id,id) WHERE conversation_bot_id IS NOT NULL'),
    ('index', 'journal_pr_followup', 'journal', 'CREATE INDEX journal_pr_followup ON journal(task_id,operation_id,git_event_id) WHERE kind=''git_pr_followup_requested'''),
    ('index', 'journal_report_result', 'journal', 'CREATE INDEX journal_report_result ON journal(task_id,run_environment_id,run_thread_id,result_run_id,id)
  WHERE kind=''report'''),
    ('index', 'journal_session_changes', 'journal', 'CREATE INDEX journal_session_changes ON journal(id,task_id) WHERE kind IN (''completed'',''cancelled'')'),
    ('index', 'journal_task', 'journal', 'CREATE INDEX journal_task ON journal(task_id,id)'),
    ('index', 'journal_task_results', 'journal', 'CREATE INDEX journal_task_results ON journal(task_id,id DESC)
  WHERE kind IN (''completed'',''report'',''cancelled'')'),
    ('index', 'local_machine_open_request', 'local_machine_connections', 'CREATE UNIQUE INDEX local_machine_open_request
      ON local_machine_connections(bot_id,task_id,environment_id,thread_id,machine_id)
      WHERE status IN (''pending'',''approved'')'),
    ('index', 'memory_revisions_document', 'memory_revisions', 'CREATE INDEX memory_revisions_document ON memory_revisions(doc_key,id DESC)'),
    ('index', 'pending_secret', 'protected_inputs', 'CREATE UNIQUE INDEX pending_secret ON protected_inputs(bot,name) WHERE status=''pending'''),
    ('index', 'policy_denied', 'policy_approvals', 'CREATE INDEX policy_denied ON policy_approvals(bot,scope,action,target,status)'),
    ('index', 'policy_pending', 'policy_approvals', 'CREATE INDEX policy_pending ON policy_approvals(status,bot)'),
    ('index', 'runs_task', 'runs', 'CREATE INDEX runs_task ON runs(task_id,id)'),
    ('index', 'session_invitations_inviter', 'session_invitations', 'CREATE INDEX session_invitations_inviter ON session_invitations(inviter_participation_id)'),
    ('index', 'session_message_interrupts_due', 'session_message_waits', 'CREATE INDEX session_message_interrupts_due ON session_message_waits(interrupt_at) WHERE interrupt_at IS NOT NULL'),
    ('index', 'session_message_sends_by_message', 'session_message_sends', 'CREATE INDEX session_message_sends_by_message ON session_message_sends(message_id)'),
    ('index', 'session_message_sends_due', 'session_message_sends', 'CREATE INDEX session_message_sends_due ON session_message_sends(interrupt_at) WHERE interrupt_at IS NOT NULL'),
    ('index', 'session_message_sends_retry', 'session_message_sends', 'CREATE INDEX session_message_sends_retry ON session_message_sends(retry_at) WHERE retry_at IS NOT NULL'),
    ('index', 'session_message_waits_participation', 'session_message_waits', 'CREATE INDEX session_message_waits_participation ON session_message_waits(bot,environment,thread)'),
    ('index', 'session_queue_cancellations_due', 'session_queue_cancellations', 'CREATE INDEX session_queue_cancellations_due ON session_queue_cancellations(retry_at) WHERE state=''pending'''),
    ('index', 'sqlite_autoindex_automation_firings_1', 'automation_firings', NULL),
    ('index', 'sqlite_autoindex_automations_1', 'automations', NULL),
    ('index', 'sqlite_autoindex_bot_creation_intents_1', 'bot_creation_intents', NULL),
    ('index', 'sqlite_autoindex_bot_creation_intents_2', 'bot_creation_intents', NULL),
    ('index', 'sqlite_autoindex_bot_creations_1', 'bot_creations', NULL),
    ('index', 'sqlite_autoindex_bot_members_1', 'bot_members', NULL),
    ('index', 'sqlite_autoindex_bot_owners_1', 'bot_owners', NULL),
    ('index', 'sqlite_autoindex_bot_pauses_1', 'bot_pauses', NULL),
    ('index', 'sqlite_autoindex_bot_t3_projects_1', 'bot_t3_projects', NULL),
    ('index', 'sqlite_autoindex_channel_artifacts_1', 'channel_artifacts', NULL),
    ('index', 'sqlite_autoindex_channel_attachments_1', 'channel_attachments', NULL),
    ('index', 'sqlite_autoindex_channel_deliveries_1', 'channel_deliveries', NULL),
    ('index', 'sqlite_autoindex_channel_deliveries_2', 'channel_deliveries', NULL),
    ('index', 'sqlite_autoindex_channel_messages_1', 'channel_messages', NULL),
    ('index', 'sqlite_autoindex_channel_notices_1', 'channel_notices', NULL),
    ('index', 'sqlite_autoindex_conversation_expansion_cursors_1', 'conversation_expansion_cursors', NULL),
    ('index', 'sqlite_autoindex_conversation_model_failures_1', 'conversation_model_failures', NULL),
    ('index', 'sqlite_autoindex_conversation_steps_1', 'conversation_steps', NULL),
    ('index', 'sqlite_autoindex_conversation_turns_1', 'conversation_turns', NULL),
    ('index', 'sqlite_autoindex_deleted_bots_1', 'deleted_bots', NULL),
    ('index', 'sqlite_autoindex_external_mcp_allowed_bots_1', 'external_mcp_allowed_bots', NULL),
    ('index', 'sqlite_autoindex_external_mcp_connections_1', 'external_mcp_connections', NULL),
    ('index', 'sqlite_autoindex_external_mcp_connections_2', 'external_mcp_connections', NULL),
    ('index', 'sqlite_autoindex_external_mcp_receipts_1', 'external_mcp_receipts', NULL),
    ('index', 'sqlite_autoindex_external_mcp_receipts_2', 'external_mcp_receipts', NULL),
    ('index', 'sqlite_autoindex_git_mutations_1', 'git_mutations', NULL),
    ('index', 'sqlite_autoindex_git_mutations_2', 'git_mutations', NULL),
    ('index', 'sqlite_autoindex_git_pr_heads_1', 'git_pr_heads', NULL),
    ('index', 'sqlite_autoindex_git_pr_operations_1', 'git_pr_operations', NULL),
    ('index', 'sqlite_autoindex_git_pr_watches_1', 'git_pr_watches', NULL),
    ('index', 'sqlite_autoindex_git_webhook_deliveries_1', 'git_webhook_deliveries', NULL),
    ('index', 'sqlite_autoindex_git_webhook_events_1', 'git_webhook_events', NULL),
    ('index', 'sqlite_autoindex_git_webhook_events_2', 'git_webhook_events', NULL),
    ('index', 'sqlite_autoindex_inbox_decisions_1', 'inbox_decisions', NULL),
    ('index', 'sqlite_autoindex_memory_documents_1', 'memory_documents', NULL),
    ('index', 'sqlite_autoindex_memory_revisions_1', 'memory_revisions', NULL),
    ('index', 'sqlite_autoindex_message_attachments_1', 'message_attachments', NULL),
    ('index', 'sqlite_autoindex_messages_1', 'messages', NULL),
    ('index', 'sqlite_autoindex_messages_2', 'messages', NULL),
    ('index', 'sqlite_autoindex_policy_approvals_1', 'policy_approvals', NULL),
    ('index', 'sqlite_autoindex_policy_rules_1', 'policy_rules', NULL),
    ('index', 'sqlite_autoindex_protected_inputs_1', 'protected_inputs', NULL),
    ('index', 'sqlite_autoindex_recent_project_assignments_1', 'recent_project_assignments', NULL),
    ('index', 'sqlite_autoindex_runs_1', 'runs', NULL),
    ('index', 'sqlite_autoindex_secret_destinations_1', 'secret_destinations', NULL),
    ('index', 'sqlite_autoindex_session_asks_1', 'session_asks', NULL),
    ('index', 'sqlite_autoindex_session_asks_2', 'session_asks', NULL),
    ('index', 'sqlite_autoindex_session_invitations_1', 'session_invitations', NULL),
    ('index', 'sqlite_autoindex_session_invitations_2', 'session_invitations', NULL),
    ('index', 'sqlite_autoindex_session_message_sends_1', 'session_message_sends', NULL),
    ('index', 'sqlite_autoindex_session_message_waits_1', 'session_message_waits', NULL),
    ('index', 'sqlite_autoindex_session_participations_1', 'session_participations', NULL),
    ('index', 'sqlite_autoindex_session_queue_cancellations_1', 'session_queue_cancellations', NULL),
    ('index', 'sqlite_autoindex_session_read_refs_1', 'session_read_refs', NULL),
    ('index', 'sqlite_autoindex_session_read_refs_2', 'session_read_refs', NULL),
    ('index', 'sqlite_autoindex_t3_connected_environments_1', 't3_connected_environments', NULL),
    ('index', 'sqlite_autoindex_t3_remote_machines_1', 't3_remote_machines', NULL),
    ('index', 'sqlite_autoindex_t3_remote_machines_2', 't3_remote_machines', NULL),
    ('index', 'task_sessions_task', 'task_sessions', 'CREATE INDEX task_sessions_task ON task_sessions(task_id,id)'),
    ('index', 'task_sessions_thread', 'task_sessions', 'CREATE INDEX task_sessions_thread ON task_sessions(environment_id,thread_id) WHERE thread_id<>'''''),
    ('index', 'tasks_bot', 'tasks', 'CREATE INDEX tasks_bot ON tasks(bot_id,id DESC)'),
    ('index', 'tasks_open', 'tasks', 'CREATE INDEX tasks_open ON tasks(bot_id,id DESC) WHERE state=''open'''),
    ('index', 'unresolved_git_pr_target', 'git_pr_operations', 'CREATE UNIQUE INDEX unresolved_git_pr_target
 ON git_pr_operations(host,base_repo,base_ref,head_repo,head_ref) WHERE status IN (''pending'',''ambiguous'')'),
    ('table', 'automation_firings', 'automation_firings', 'CREATE TABLE automation_firings(
  dedupe_key TEXT NOT NULL, bot_id TEXT NOT NULL, fired_at INTEGER NOT NULL, receipts TEXT NOT NULL,
  PRIMARY KEY(dedupe_key,bot_id))'),
    ('table', 'automations', 'automations', 'CREATE TABLE automations(
  id INTEGER PRIMARY KEY, bot_id TEXT NOT NULL, kind TEXT NOT NULL CHECK(kind IN (''schedule'',''reminder'',''trigger'')),
  definition TEXT NOT NULL, routing TEXT NOT NULL, status TEXT NOT NULL CHECK(status IN (''active'',''inactive'',''canceled'',''delivered'',''failed'')),
  next_run_at INTEGER, created_by TEXT NOT NULL, created_at INTEGER NOT NULL, config_id TEXT, error TEXT,
  UNIQUE(bot_id,config_id))'),
    ('table', 'bot_creation_intents', 'bot_creation_intents', 'CREATE TABLE bot_creation_intents(
 request_key TEXT PRIMARY KEY,target TEXT UNIQUE NOT NULL,person TEXT NOT NULL)'),
    ('table', 'bot_creations', 'bot_creations', 'CREATE TABLE bot_creations(id INTEGER PRIMARY KEY,bot TEXT,target TEXT,name TEXT,
 request_key TEXT UNIQUE NOT NULL,source_message_id INTEGER REFERENCES messages(id))'),
    ('table', 'bot_members', 'bot_members', 'CREATE TABLE bot_members(bot TEXT NOT NULL,person TEXT NOT NULL,PRIMARY KEY(bot,person))'),
    ('table', 'bot_owners', 'bot_owners', 'CREATE TABLE bot_owners(bot TEXT PRIMARY KEY,person TEXT NOT NULL)'),
    ('table', 'bot_pauses', 'bot_pauses', 'CREATE TABLE bot_pauses(bot TEXT PRIMARY KEY)'),
    ('table', 'bot_t3_projects', 'bot_t3_projects', 'CREATE TABLE bot_t3_projects(
  bot_id TEXT NOT NULL, environment_id TEXT NOT NULL, project_id TEXT NOT NULL,
  PRIMARY KEY(bot_id,environment_id))'),
    ('table', 'channel_artifacts', 'channel_artifacts', 'CREATE TABLE channel_artifacts(
      id TEXT PRIMARY KEY REFERENCES channel_deliveries(id),
      title TEXT NOT NULL, html TEXT NOT NULL)'),
    ('table', 'channel_attachments', 'channel_attachments', 'CREATE TABLE channel_attachments(
      id INTEGER PRIMARY KEY, message_id INTEGER NOT NULL REFERENCES channel_messages(message_id),
      position INTEGER NOT NULL, name TEXT NOT NULL, mime_type TEXT NOT NULL, bytes BLOB NOT NULL,
      UNIQUE(message_id,position))'),
    ('table', 'channel_deliveries', 'channel_deliveries', 'CREATE TABLE channel_deliveries(
      id TEXT PRIMARY KEY, source_id INTEGER NOT NULL REFERENCES channel_messages(message_id),
      reply_id INTEGER UNIQUE REFERENCES journal(id),
      operation TEXT NOT NULL, payload TEXT NOT NULL,
      state TEXT NOT NULL DEFAULT ''pending'' CHECK(state IN (''pending'',''unknown'',''accepted'',''rejected'',''unsupported'')),
      external_id TEXT NOT NULL DEFAULT '''', next_attempt INTEGER NOT NULL DEFAULT 0, reason TEXT NOT NULL DEFAULT '''')'),
    ('table', 'channel_messages', 'channel_messages', 'CREATE TABLE channel_messages(
      message_id INTEGER PRIMARY KEY REFERENCES messages(id),
      event_key TEXT NOT NULL UNIQUE, scope_key TEXT NOT NULL, origin TEXT NOT NULL,
      sender_id TEXT NOT NULL, person_id TEXT NOT NULL)'),
    ('table', 'channel_notices', 'channel_notices', 'CREATE TABLE channel_notices(
      source_id INTEGER NOT NULL REFERENCES channel_messages(message_id), reason TEXT NOT NULL,
      PRIMARY KEY(source_id,reason))'),
    ('table', 'conversation_compactions', 'conversation_compactions', 'CREATE TABLE conversation_compactions(
        id INTEGER PRIMARY KEY, bot_id TEXT NOT NULL, start_message_id INTEGER NOT NULL REFERENCES journal(id),
        end_message_id INTEGER NOT NULL REFERENCES journal(id), summary TEXT NOT NULL, original_count INTEGER NOT NULL,
        created_at INTEGER NOT NULL, created_by TEXT NOT NULL)'),
    ('table', 'conversation_expansion_cursors', 'conversation_expansion_cursors', 'CREATE TABLE conversation_expansion_cursors(
        id INTEGER PRIMARY KEY, bot_id TEXT NOT NULL, message_id INTEGER NOT NULL REFERENCES journal(id),
        byte_offset INTEGER NOT NULL, redaction_revision TEXT NOT NULL, end_message_id INTEGER NOT NULL,
        query_message_id INTEGER NOT NULL, query_step INTEGER NOT NULL,
        FOREIGN KEY(query_message_id,query_step) REFERENCES conversation_steps(message_id,step),
        UNIQUE(bot_id,message_id,byte_offset,redaction_revision,end_message_id,query_message_id,query_step))'),
    ('table', 'conversation_model_failures', 'conversation_model_failures', 'CREATE TABLE conversation_model_failures(
  attempt_id INTEGER PRIMARY KEY REFERENCES model_attempts(id),
  message_id INTEGER NOT NULL REFERENCES conversation_turns(message_id),
  step INTEGER NOT NULL,
  reason TEXT NOT NULL,
  repair_attempt_id INTEGER UNIQUE REFERENCES model_attempts(id) ON DELETE SET NULL)'),
    ('table', 'conversation_retries', 'conversation_retries', 'CREATE TABLE conversation_retries(
  message_id INTEGER PRIMARY KEY REFERENCES conversation_turns(message_id),
  failures INTEGER NOT NULL CHECK(failures BETWEEN 1 AND 7),
  retry_at INTEGER NOT NULL)'),
    ('table', 'conversation_steps', 'conversation_steps', 'CREATE TABLE conversation_steps(
  message_id INTEGER NOT NULL REFERENCES conversation_turns(message_id), step INTEGER NOT NULL,
  attempt_id INTEGER, decision TEXT CHECK(json_type(decision)=''array''), effect TEXT,
  result TEXT CHECK(json_type(result)=''array''),
  PRIMARY KEY(message_id,step))'),
    ('table', 'conversation_turns', 'conversation_turns', 'CREATE TABLE conversation_turns(
  message_id INTEGER PRIMARY KEY REFERENCES messages(id),
  status TEXT NOT NULL CHECK(status IN (''running'',''policy_waiting'',''done'')),
  reserved_attempt INTEGER,
  reply_id INTEGER UNIQUE REFERENCES journal(id),
  silent INTEGER NOT NULL DEFAULT 0 CHECK(silent IN (0,1)))'),
    ('table', 'deleted_bots', 'deleted_bots', 'CREATE TABLE deleted_bots(bot TEXT PRIMARY KEY)'),
    ('table', 'external_mcp_allowed_bots', 'external_mcp_allowed_bots', 'CREATE TABLE external_mcp_allowed_bots(
 connection_id TEXT NOT NULL REFERENCES external_mcp_connections(id), bot_id TEXT NOT NULL,
 PRIMARY KEY(connection_id,bot_id)
)'),
    ('table', 'external_mcp_connections', 'external_mcp_connections', 'CREATE TABLE external_mcp_connections(
 id TEXT PRIMARY KEY, person_id TEXT NOT NULL, token_digest TEXT UNIQUE
)'),
    ('table', 'external_mcp_receipts', 'external_mcp_receipts', 'CREATE TABLE external_mcp_receipts(
 connection_id TEXT NOT NULL REFERENCES external_mcp_connections(id), request_id TEXT NOT NULL,
 request_digest TEXT NOT NULL, task_id INTEGER NOT NULL UNIQUE REFERENCES tasks(id),
 PRIMARY KEY(connection_id,request_id)
)'),
    ('table', 'git_mutations', 'git_mutations', 'CREATE TABLE git_mutations(
 invocation TEXT NOT NULL, task_id INTEGER NOT NULL REFERENCES tasks(id), dedupe TEXT, result TEXT,
 PRIMARY KEY(task_id,invocation), UNIQUE(task_id,dedupe))'),
    ('table', 'git_pr_heads', 'git_pr_heads', 'CREATE TABLE git_pr_heads(
 host TEXT NOT NULL, repo TEXT NOT NULL, pr_number INTEGER NOT NULL, event_cursor INTEGER NOT NULL,
 head_sha TEXT NOT NULL, synchronized INTEGER NOT NULL CHECK(synchronized IN (0,1)),
 PRIMARY KEY(host,repo,pr_number,event_cursor))'),
    ('table', 'git_pr_operations', 'git_pr_operations', 'CREATE TABLE git_pr_operations(
 operation_id TEXT PRIMARY KEY NOT NULL, host TEXT NOT NULL, base_repo TEXT NOT NULL,
 base_ref TEXT NOT NULL, head_repo TEXT NOT NULL, head_ref TEXT NOT NULL,
 task_id INTEGER NOT NULL REFERENCES tasks(id), bot_id TEXT NOT NULL, run TEXT NOT NULL, invocation TEXT NOT NULL,
 event_cursor INTEGER NOT NULL, status TEXT NOT NULL CHECK(status IN (''pending'',''created'',''ambiguous'',''failed'')),
 pr_number INTEGER, url TEXT, candidates TEXT NOT NULL DEFAULT ''[]'')'),
    ('table', 'git_pr_watches', 'git_pr_watches', 'CREATE TABLE git_pr_watches(
 host TEXT NOT NULL, repo TEXT NOT NULL, pr_number INTEGER NOT NULL,
 task_id INTEGER NOT NULL REFERENCES tasks(id), bot_id TEXT NOT NULL, run TEXT NOT NULL,
 url TEXT NOT NULL, event_cursor INTEGER NOT NULL,
 PRIMARY KEY(host,repo,pr_number))'),
    ('table', 'git_webhook_deliveries', 'git_webhook_deliveries', 'CREATE TABLE git_webhook_deliveries(
 event INTEGER NOT NULL REFERENCES git_webhook_events(id) ON DELETE CASCADE, pr_number INTEGER NOT NULL,
 PRIMARY KEY(event,pr_number))'),
    ('table', 'git_webhook_events', 'git_webhook_events', 'CREATE TABLE git_webhook_events(
 id INTEGER PRIMARY KEY, host TEXT NOT NULL, event_id TEXT NOT NULL, repo TEXT NOT NULL,
 data TEXT NOT NULL, payload_digest TEXT, UNIQUE(host,event_id), UNIQUE(host,payload_digest))'),
    ('table', 'inbox_decisions', 'inbox_decisions', 'CREATE TABLE inbox_decisions(
    id INTEGER PRIMARY KEY, bot_id TEXT NOT NULL, item_kind TEXT NOT NULL, item_id INTEGER NOT NULL,
    task_id INTEGER REFERENCES tasks(id),
    decided_by TEXT NOT NULL, decided_at INTEGER NOT NULL, decision TEXT NOT NULL,
    UNIQUE(bot_id,item_kind,item_id))'),
    ('table', 'journal', 'journal', 'CREATE TABLE journal(
  id INTEGER PRIMARY KEY, task_id INTEGER REFERENCES tasks(id),
  time INTEGER NOT NULL, kind TEXT NOT NULL, data TEXT NOT NULL, conversation_bot_id TEXT,
  run_environment_id TEXT, run_thread_id TEXT, run_id TEXT, run_gateway_id TEXT,
  result_run_id TEXT, run_status TEXT, message_id INTEGER,
  git_event_id TEXT, operation_id TEXT,
  reply_to_message_id INTEGER, conversation_route TEXT, conversation_status TEXT,
  session_participation_id INTEGER, session_stop_id INTEGER,
  CHECK(task_id IS NOT NULL OR conversation_bot_id IS NOT NULL))'),
    ('table', 'local_machine_connections', 'local_machine_connections', 'CREATE TABLE local_machine_connections(
      id INTEGER PRIMARY KEY, bot_id TEXT NOT NULL, task_id INTEGER NOT NULL REFERENCES tasks(id),
      environment_id TEXT NOT NULL, thread_id TEXT NOT NULL, requested_run_id TEXT NOT NULL,
      machine_id TEXT NOT NULL, machine_owner TEXT NOT NULL, rules TEXT NOT NULL,
      status TEXT NOT NULL CHECK(status IN (''pending'',''approved'',''declined'',''disconnected'')),
      decided_by TEXT, decided_at INTEGER)'),
    ('table', 'managed_web_pending', 'managed_web_pending', 'CREATE TABLE managed_web_pending(
 person TEXT PRIMARY KEY, verifier TEXT NOT NULL, expires_at INTEGER NOT NULL
) WITHOUT ROWID'),
    ('table', 'managed_web_users', 'managed_web_users', 'CREATE TABLE managed_web_users(
 person TEXT PRIMARY KEY, verifier TEXT NOT NULL,
 admin INTEGER NOT NULL CHECK(admin IN (0,1)), revoked INTEGER NOT NULL CHECK(revoked IN (0,1))
) WITHOUT ROWID'),
    ('table', 'memory_documents', 'memory_documents', 'CREATE TABLE memory_documents(
  doc_key TEXT PRIMARY KEY, scope_kind TEXT NOT NULL, owner_bot TEXT, doc_id TEXT NOT NULL,
  content TEXT NOT NULL, version INTEGER NOT NULL, updated_at INTEGER NOT NULL,
  CHECK((scope_kind=''private'' AND owner_bot IS NOT NULL) OR (scope_kind=''shared'' AND owner_bot IS NULL)))'),
    ('table', 'memory_revisions', 'memory_revisions', 'CREATE TABLE memory_revisions(
  id INTEGER PRIMARY KEY, doc_key TEXT NOT NULL REFERENCES memory_documents(doc_key),
  version INTEGER NOT NULL, base_version INTEGER NOT NULL, author TEXT NOT NULL,
  diff_summary TEXT NOT NULL, previous_content TEXT NOT NULL, new_content TEXT NOT NULL,
  reverted_from INTEGER REFERENCES memory_revisions(id), created_at INTEGER NOT NULL, source TEXT,
  UNIQUE(doc_key,version))'),
    ('table', 'message_attachments', 'message_attachments', 'CREATE TABLE message_attachments(
 message_id INTEGER NOT NULL REFERENCES messages(id), attachment_id TEXT NOT NULL,
 metadata TEXT NOT NULL, payload TEXT NOT NULL, PRIMARY KEY(message_id,attachment_id))'),
    ('table', 'messages', 'messages', 'CREATE TABLE messages(
  id INTEGER PRIMARY KEY REFERENCES journal(id), bot_id TEXT NOT NULL,
  client_message_id TEXT NOT NULL, sequence INTEGER NOT NULL,
  reply_to INTEGER, text TEXT NOT NULL, routing TEXT NOT NULL,
  person_id TEXT NOT NULL, person_root INTEGER NOT NULL CHECK(person_root IN (0,1)),
  principal_source INTEGER NOT NULL CHECK(principal_source IN (0,1,2,3,4,5)),
  UNIQUE(bot_id,person_id,client_message_id), UNIQUE(bot_id,sequence))'),
    ('table', 'model_attempts', 'model_attempts', 'CREATE TABLE model_attempts(
  id INTEGER PRIMARY KEY, budget_id TEXT NOT NULL,
  purpose TEXT NOT NULL, time INTEGER NOT NULL,
  message_id INTEGER REFERENCES messages(id), usage TEXT)'),
    ('table', 'policy_approvals', 'policy_approvals', 'CREATE TABLE policy_approvals(
 id INTEGER PRIMARY KEY, operation TEXT NOT NULL UNIQUE, bot TEXT NOT NULL,
 action TEXT NOT NULL,target TEXT NOT NULL,fingerprint TEXT NOT NULL,preview TEXT NOT NULL,
 scope TEXT NOT NULL, requester TEXT NOT NULL, anchor INTEGER NOT NULL, turn INTEGER NOT NULL,
 task INTEGER NOT NULL,
 created_at INTEGER NOT NULL,expires_at INTEGER,mode_revision INTEGER NOT NULL,
 status TEXT NOT NULL DEFAULT ''pending''
)'),
    ('table', 'policy_journal', 'policy_journal', 'CREATE TABLE policy_journal(id INTEGER PRIMARY KEY,time INTEGER,actor TEXT,bot TEXT,action TEXT,details TEXT)'),
    ('table', 'policy_rules', 'policy_rules', 'CREATE TABLE policy_rules(id INTEGER PRIMARY KEY,kind TEXT NOT NULL CHECK(kind IN (''allow'',''ask'',''never'')),
 action TEXT NOT NULL,target TEXT NOT NULL,created_at INTEGER NOT NULL,exact INTEGER NOT NULL,UNIQUE(kind,action,target))'),
    ('table', 'policy_settings', 'policy_settings', 'CREATE TABLE policy_settings(id INTEGER PRIMARY KEY CHECK(id=1),mode TEXT NOT NULL CHECK(mode IN (''full'',''supervised'')), revision INTEGER NOT NULL)'),
    ('table', 'protected_inputs', 'protected_inputs', 'CREATE TABLE protected_inputs(id INTEGER PRIMARY KEY,bot TEXT,name TEXT,file TEXT NOT NULL UNIQUE,
 status TEXT DEFAULT ''pending'',source_message_id INTEGER REFERENCES messages(id))'),
    ('table', 'recent_project_assignments', 'recent_project_assignments', 'CREATE TABLE recent_project_assignments(person TEXT PRIMARY KEY,environment_id TEXT NOT NULL,project_id TEXT NOT NULL)'),
    ('table', 'runs', 'runs', 'CREATE TABLE runs(
  id INTEGER PRIMARY KEY, task_id INTEGER NOT NULL REFERENCES tasks(id),
  session_id INTEGER NOT NULL REFERENCES task_sessions(id),
  environment_id TEXT NOT NULL, thread_id TEXT NOT NULL, run_id TEXT NOT NULL, link TEXT NOT NULL,
  UNIQUE(environment_id,thread_id,run_id))'),
    ('table', 'secret_destinations', 'secret_destinations', 'CREATE TABLE secret_destinations(destination TEXT PRIMARY KEY)'),
    ('table', 'session_asks', 'session_asks', 'CREATE TABLE session_asks(
 person_id TEXT NOT NULL, request_id TEXT NOT NULL,
 participation_id INTEGER NOT NULL REFERENCES session_participations(id),
 request_digest TEXT NOT NULL, message_id INTEGER NOT NULL UNIQUE REFERENCES messages(id),
 PRIMARY KEY(person_id,request_id))'),
    ('table', 'session_invitations', 'session_invitations', 'CREATE TABLE session_invitations(
 source_message_id INTEGER NOT NULL, step INTEGER NOT NULL,
 inviter_participation_id INTEGER NOT NULL REFERENCES session_participations(id),
 participation_id INTEGER NOT NULL REFERENCES session_participations(id),
 depth INTEGER NOT NULL CHECK(depth BETWEEN 1 AND 3),
 message_id INTEGER NOT NULL UNIQUE REFERENCES messages(id),
 PRIMARY KEY(source_message_id,step),
 FOREIGN KEY(source_message_id,step) REFERENCES conversation_steps(message_id,step))'),
    ('table', 'session_message_sends', 'session_message_sends', 'CREATE TABLE session_message_sends(
  action TEXT PRIMARY KEY,
  message_id INTEGER NOT NULL REFERENCES messages(id),
  environment TEXT NOT NULL, thread TEXT NOT NULL, gateway_environment TEXT NOT NULL,
  instruction TEXT NOT NULL, interrupt_at INTEGER, step INTEGER,
  tool TEXT NOT NULL DEFAULT ''message_session'', project TEXT NOT NULL DEFAULT '''',
  task_session_id INTEGER REFERENCES task_sessions(id),
  -- An answer''s Run, link, question ID and values, so an uncertain answer can be reconciled.
  answer TEXT,
  -- When an uncertain send of an open task is next checked with T3.
  retry_at INTEGER)'),
    ('table', 'session_message_waits', 'session_message_waits', 'CREATE TABLE session_message_waits(
  message_id INTEGER NOT NULL REFERENCES messages(id),
  bot TEXT NOT NULL, environment TEXT NOT NULL, thread TEXT NOT NULL, run TEXT NOT NULL, title TEXT NOT NULL,
  gateway_environment TEXT NOT NULL DEFAULT '''',
  notified INTEGER NOT NULL DEFAULT 0,
  task_id INTEGER REFERENCES tasks(id), task_session_id INTEGER REFERENCES task_sessions(id),
  delivery TEXT NOT NULL DEFAULT ''started'', link TEXT NOT NULL DEFAULT '''',
  run_finished INTEGER NOT NULL DEFAULT 0, interrupt_at INTEGER, session_missing INTEGER NOT NULL DEFAULT 0,
  wake_on_end INTEGER NOT NULL DEFAULT 1 CHECK(wake_on_end IN (0,1)),
  wake_skipped INTEGER NOT NULL DEFAULT 0 CHECK(wake_skipped IN (0,1)),
  PRIMARY KEY(message_id,environment,thread,run))'),
    ('table', 'session_participations', 'session_participations', 'CREATE TABLE session_participations(
 id INTEGER PRIMARY KEY,
 bot_id TEXT NOT NULL, environment_id TEXT NOT NULL, thread_id TEXT NOT NULL, person_id TEXT NOT NULL,
 state TEXT NOT NULL CHECK(state IN (''active'',''removed'',''left'')),
 stopped_through INTEGER NOT NULL DEFAULT 0,
 UNIQUE(bot_id,environment_id,thread_id))'),
    ('table', 'session_queue_cancellations', 'session_queue_cancellations', 'CREATE TABLE session_queue_cancellations(
 participation_id INTEGER NOT NULL REFERENCES session_participations(id), run TEXT NOT NULL,
 stop_id INTEGER NOT NULL REFERENCES journal(id),
 state TEXT NOT NULL DEFAULT ''pending'' CHECK(state IN (''pending'',''cancelled'',''started'',''unavailable'')),
 retry_at INTEGER NOT NULL DEFAULT 0,
 PRIMARY KEY(participation_id,run))'),
    ('table', 'session_read_refs', 'session_read_refs', 'CREATE TABLE session_read_refs(
  ref TEXT PRIMARY KEY, bot TEXT NOT NULL, kind INTEGER NOT NULL,
  environment TEXT NOT NULL, thread TEXT NOT NULL, payload TEXT NOT NULL,
  UNIQUE(bot,kind,environment,thread,payload))'),
    ('table', 't3_connected_environments', 't3_connected_environments', 'CREATE TABLE t3_connected_environments(environment_id TEXT PRIMARY KEY)'),
    ('table', 't3_connector', 't3_connector', 'CREATE TABLE t3_connector(
 singleton INTEGER PRIMARY KEY CHECK(singleton=1), id TEXT NOT NULL, person_id TEXT NOT NULL,
 token_digest TEXT NOT NULL, port INTEGER NOT NULL)'),
    ('table', 't3_remote_machines', 't3_remote_machines', 'CREATE TABLE t3_remote_machines(
 id TEXT PRIMARY KEY, name TEXT NOT NULL, person_id TEXT NOT NULL, token_digest TEXT NOT NULL UNIQUE)'),
    ('table', 'task_sessions', 'task_sessions', 'CREATE TABLE task_sessions(
  id INTEGER PRIMARY KEY, task_id INTEGER NOT NULL REFERENCES tasks(id),
  name TEXT NOT NULL, environment_id TEXT NOT NULL, gateway_environment_id TEXT NOT NULL,
  project_id TEXT NOT NULL, thread_id TEXT NOT NULL, run_id TEXT NOT NULL, link TEXT NOT NULL,
  status TEXT NOT NULL CHECK(status IN (''sending'',''running'',''question'',''finished'',''failed'',''interrupted'',''unknown'')),
  data TEXT NOT NULL)'),
    ('table', 'tasks', 'tasks', 'CREATE TABLE tasks(
  id INTEGER PRIMARY KEY, bot_id TEXT NOT NULL,
  state TEXT NOT NULL CHECK(state IN (''open'',''completed'',''cancelled'')),
  request TEXT NOT NULL, done_when TEXT NOT NULL,
  source_message_id INTEGER, trigger_data TEXT,
  origin_environment_id TEXT, origin_thread_id TEXT, origin_gateway_environment_id TEXT, origin_title TEXT,
  created_at INTEGER NOT NULL, data TEXT NOT NULL)'),
    ('table', 'web_identity_required', 'web_identity_required', 'CREATE TABLE web_identity_required(id INTEGER PRIMARY KEY CHECK(id=1))'),
    ('trigger', 'stop_terminal_pr_watches', 'tasks', 'CREATE TRIGGER stop_terminal_pr_watches AFTER UPDATE OF state ON tasks
WHEN new.state IN (''completed'',''cancelled'') AND old.state<>new.state
BEGIN
  DELETE FROM git_pr_watches WHERE task_id=new.id;
END'),
    ('view', 'channel_posts', 'channel_posts', 'CREATE VIEW channel_posts AS
      SELECT d.rowid AS sequence,d.reply_id,d.external_id,d.payload,c.scope_key,m.bot_id
      FROM channel_deliveries d JOIN channel_messages c ON c.message_id=d.source_id
      JOIN messages m ON m.id=c.message_id
      WHERE d.state=''accepted'' AND d.external_id!=''''
      AND d.operation IN (''reply'',''channel_send_attachment'',''publish_artifact'')'),
    ('view', 'channel_tasks', 'channel_tasks', 'CREATE VIEW channel_tasks AS
      SELECT t.id AS task_id,c.message_id,c.scope_key FROM tasks t JOIN channel_messages c
      ON c.message_id=t.source_message_id'),
    ('view', 'compactable_messages', 'compactable_messages', 'CREATE VIEW compactable_messages AS
        SELECT j.id,coalesce(j.conversation_bot_id,t.bot_id) bot_id,j.kind,j.task_id,j.data,
          CASE j.kind
            WHEN ''conversation_message'' THEN j.id
            WHEN ''conversation_reply'' THEN j.reply_to_message_id
            ELSE t.source_message_id
          END source_message_id,
          CASE j.kind
            WHEN ''conversation_message'' THEN m.text
            WHEN ''report'' THEN json_extract(j.data,''$.report'')
            ELSE json_extract(j.data,''$.text'')
          END text
        FROM journal j LEFT JOIN messages m ON m.id=j.id LEFT JOIN tasks t ON t.id=j.task_id
        WHERE (j.conversation_bot_id IS NOT NULL AND j.kind IN (''conversation_message'',''conversation_reply''))
          OR (j.conversation_bot_id IS NULL AND j.kind IN (''completed'',''cancelled'',''report''))'),
    ('view', 'conversation_input_status', 'conversation_input_status', 'CREATE VIEW conversation_input_status AS
SELECT t.message_id,
  CASE t.status WHEN ''policy_waiting'' THEN ''needs_you''
                WHEN ''done'' THEN CASE WHEN t.silent=1 THEN ''done'' ELSE coalesce(
                  (SELECT conversation_status FROM journal WHERE id=t.reply_id),''access_revoked'') END
  END AS status
FROM conversation_turns t');
