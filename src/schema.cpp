#include "database.hpp"
#include "flock/types.hpp"

#include <string>
#include <utility>

#include <sqlite3.h>

namespace flockv0 {
namespace {
constexpr Id applicationId = 0x464c4f43;
constexpr Id schemaVersion = 33;

void applySchema(sqlite3* db) {
    constexpr auto schema = R"SQL(
CREATE TABLE tasks(
  id INTEGER PRIMARY KEY, bot_id TEXT NOT NULL,
  state TEXT NOT NULL CHECK(state IN ('open','completed','cancelled')),
  request TEXT NOT NULL, done_when TEXT NOT NULL,
  source_message_id INTEGER, trigger_data TEXT,
  origin_environment_id TEXT, origin_thread_id TEXT, origin_gateway_environment_id TEXT, origin_title TEXT,
  created_at INTEGER NOT NULL, data TEXT NOT NULL);
CREATE INDEX tasks_bot ON tasks(bot_id,id DESC);
CREATE INDEX tasks_open ON tasks(bot_id,id DESC) WHERE state='open';
CREATE TABLE task_sessions(
  id INTEGER PRIMARY KEY, task_id INTEGER NOT NULL REFERENCES tasks(id),
  name TEXT NOT NULL, environment_id TEXT NOT NULL, gateway_environment_id TEXT NOT NULL,
  project_id TEXT NOT NULL, thread_id TEXT NOT NULL, run_id TEXT NOT NULL, link TEXT NOT NULL,
  status TEXT NOT NULL CHECK(status IN ('sending','running','question','finished','failed','interrupted','unknown')),
  data TEXT NOT NULL);
CREATE INDEX task_sessions_task ON task_sessions(task_id,id);
CREATE INDEX task_sessions_thread ON task_sessions(environment_id,thread_id) WHERE thread_id<>'';
CREATE TABLE journal(
  id INTEGER PRIMARY KEY, task_id INTEGER REFERENCES tasks(id),
  time INTEGER NOT NULL, kind TEXT NOT NULL, data TEXT NOT NULL, conversation_bot_id TEXT,
  wait_id INTEGER, wait_reason TEXT, user_answer_conversation INTEGER CHECK(user_answer_conversation IN (0,1)),
  task_question_message_id INTEGER REFERENCES journal(id),
  action_id TEXT, run_environment_id TEXT, run_thread_id TEXT, run_id TEXT, run_gateway_id TEXT,
  result_run_id TEXT, run_status TEXT, revision_id INTEGER, stop_requested INTEGER CHECK(stop_requested IN (0,1)),
  message_id INTEGER, instruction_step INTEGER,
  git_event_id TEXT, operation_id TEXT,
  reply_to_message_id INTEGER, conversation_route TEXT, conversation_status TEXT,
  session_participation_id INTEGER, session_stop_id INTEGER, feedback_event_id INTEGER,
  CHECK(task_id IS NOT NULL OR conversation_bot_id IS NOT NULL));
CREATE INDEX journal_task ON journal(task_id,id);
CREATE UNIQUE INDEX bot_setup_operation ON journal(operation_id) WHERE kind='bot_setup_updated';
CREATE INDEX journal_report_result ON journal(task_id,run_environment_id,run_thread_id,result_run_id,id)
  WHERE kind='report';
CREATE TABLE bot_t3_projects(
  bot_id TEXT NOT NULL, environment_id TEXT NOT NULL, project_id TEXT NOT NULL,
  PRIMARY KEY(bot_id,environment_id));
CREATE TABLE runs(
  id INTEGER PRIMARY KEY, task_id INTEGER NOT NULL REFERENCES tasks(id),
  session_id INTEGER NOT NULL REFERENCES task_sessions(id),
  environment_id TEXT NOT NULL, thread_id TEXT NOT NULL, run_id TEXT NOT NULL, link TEXT NOT NULL,
  UNIQUE(environment_id,thread_id,run_id));
CREATE INDEX runs_task ON runs(task_id,id);
CREATE TABLE session_read_refs(
  ref TEXT PRIMARY KEY, bot TEXT NOT NULL, kind INTEGER NOT NULL,
  environment TEXT NOT NULL, thread TEXT NOT NULL, payload TEXT NOT NULL,
  UNIQUE(bot,kind,environment,thread,payload));
CREATE INDEX journal_session_changes ON journal(id,task_id) WHERE kind IN ('completed','cancelled');
CREATE INDEX journal_pr_followup ON journal(task_id,operation_id,git_event_id) WHERE kind='git_pr_followup_requested';
CREATE INDEX journal_tool_feedback ON journal(task_id,feedback_event_id,id) WHERE kind='tool_error';

CREATE TABLE web_identity_required(id INTEGER PRIMARY KEY CHECK(id=1));
CREATE TABLE policy_settings(id INTEGER PRIMARY KEY CHECK(id=1),mode TEXT NOT NULL CHECK(mode IN ('full','supervised')), revision INTEGER NOT NULL);
INSERT INTO policy_settings VALUES(1,'full',0);
CREATE TABLE policy_rules(id INTEGER PRIMARY KEY,kind TEXT NOT NULL CHECK(kind IN ('allow','ask','never')),
 action TEXT NOT NULL,target TEXT NOT NULL,created_at INTEGER NOT NULL,exact INTEGER NOT NULL,UNIQUE(kind,action,target));
CREATE TABLE policy_approvals(
 id INTEGER PRIMARY KEY, operation TEXT NOT NULL UNIQUE, bot TEXT NOT NULL,
 action TEXT NOT NULL,target TEXT NOT NULL,fingerprint TEXT NOT NULL,preview TEXT NOT NULL,
 scope TEXT NOT NULL, requester TEXT NOT NULL, anchor INTEGER NOT NULL, turn INTEGER NOT NULL,
 task INTEGER NOT NULL, revision INTEGER NOT NULL,generation INTEGER NOT NULL,
 created_at INTEGER NOT NULL,expires_at INTEGER,mode_revision INTEGER NOT NULL,
 status TEXT NOT NULL DEFAULT 'pending',
 wait_id INTEGER NOT NULL DEFAULT 0, card_generation INTEGER NOT NULL, resume_state TEXT NOT NULL DEFAULT ''
);
CREATE INDEX policy_pending ON policy_approvals(status,bot);
CREATE INDEX policy_denied ON policy_approvals(bot,scope,action,target,status);
CREATE TABLE secret_destinations(destination TEXT PRIMARY KEY);
CREATE TABLE bot_owners(bot TEXT PRIMARY KEY,person TEXT NOT NULL);
CREATE TABLE bot_members(bot TEXT NOT NULL,person TEXT NOT NULL,PRIMARY KEY(bot,person));
CREATE TABLE recent_project_assignments(person TEXT PRIMARY KEY,environment_id TEXT NOT NULL,project_id TEXT NOT NULL);
CREATE TABLE policy_journal(id INTEGER PRIMARY KEY,time INTEGER,actor TEXT,bot TEXT,action TEXT,details TEXT);
CREATE TABLE protected_inputs(id INTEGER PRIMARY KEY,bot TEXT,name TEXT,file TEXT NOT NULL UNIQUE,
 status TEXT DEFAULT 'pending',source_message_id INTEGER REFERENCES messages(id));
CREATE UNIQUE INDEX pending_secret ON protected_inputs(bot,name) WHERE status='pending';
CREATE UNIQUE INDEX fulfilled_secret ON protected_inputs(name) WHERE status='fulfilled';
CREATE TABLE bot_creations(id INTEGER PRIMARY KEY,bot TEXT,target TEXT,name TEXT,
 request_key TEXT UNIQUE NOT NULL,source_message_id INTEGER REFERENCES messages(id));
CREATE TABLE bot_creation_intents(
 request_key TEXT PRIMARY KEY,target TEXT UNIQUE NOT NULL,person TEXT NOT NULL);

CREATE INDEX journal_bot ON journal(conversation_bot_id,id) WHERE conversation_bot_id IS NOT NULL;
CREATE INDEX journal_task_results ON journal(task_id,id DESC)
  WHERE kind IN ('completed','report','cancelled');
CREATE TABLE messages(
  id INTEGER PRIMARY KEY REFERENCES journal(id), bot_id TEXT NOT NULL,
  client_message_id TEXT NOT NULL, sequence INTEGER NOT NULL,
  reply_to INTEGER, text TEXT NOT NULL, routing TEXT NOT NULL,
  person_id TEXT NOT NULL, person_root INTEGER NOT NULL CHECK(person_root IN (0,1)),
  principal_source INTEGER NOT NULL CHECK(principal_source IN (0,1,2,3,4,5)),
  UNIQUE(bot_id,person_id,client_message_id), UNIQUE(bot_id,sequence));
CREATE TABLE conversation_turns(
  message_id INTEGER PRIMARY KEY REFERENCES messages(id),
  status TEXT NOT NULL CHECK(status IN ('running','policy_waiting','done')),
  reserved_attempt INTEGER,
  reply_id INTEGER UNIQUE REFERENCES journal(id),
  silent INTEGER NOT NULL DEFAULT 0 CHECK(silent IN (0,1)));
CREATE INDEX conversation_turns_running ON conversation_turns(message_id) WHERE status='running';
CREATE VIEW conversation_input_status AS
SELECT t.message_id,
  CASE t.status WHEN 'policy_waiting' THEN 'needs_you'
                WHEN 'done' THEN CASE WHEN t.silent=1 THEN 'done' ELSE coalesce(
                  (SELECT conversation_status FROM journal WHERE id=t.reply_id),'access_revoked') END
  END AS status
FROM conversation_turns t;
CREATE TABLE conversation_retries(
  message_id INTEGER PRIMARY KEY REFERENCES conversation_turns(message_id),
  failures INTEGER NOT NULL CHECK(failures BETWEEN 1 AND 7),
  retry_at INTEGER NOT NULL);
CREATE TABLE conversation_steps(
  message_id INTEGER NOT NULL REFERENCES conversation_turns(message_id), step INTEGER NOT NULL,
  attempt_id INTEGER, decision TEXT CHECK(json_type(decision)='array'), effect TEXT,
  result TEXT CHECK(json_type(result)='array'),
  PRIMARY KEY(message_id,step));
CREATE TABLE session_message_waits(
  message_id INTEGER NOT NULL REFERENCES messages(id),
  bot TEXT NOT NULL, environment TEXT NOT NULL, thread TEXT NOT NULL, run TEXT NOT NULL, title TEXT NOT NULL,
  gateway_environment TEXT NOT NULL DEFAULT '',
  notified INTEGER NOT NULL DEFAULT 0,
  task_id INTEGER REFERENCES tasks(id), task_session_id INTEGER REFERENCES task_sessions(id),
  delivery TEXT NOT NULL DEFAULT 'started', link TEXT NOT NULL DEFAULT '',
  run_finished INTEGER NOT NULL DEFAULT 0, interrupt_at INTEGER, session_missing INTEGER NOT NULL DEFAULT 0,
  wake_on_end INTEGER NOT NULL DEFAULT 1 CHECK(wake_on_end IN (0,1)),
  wake_skipped INTEGER NOT NULL DEFAULT 0 CHECK(wake_skipped IN (0,1)),
  PRIMARY KEY(message_id,environment,thread,run));
CREATE INDEX session_message_interrupts_due ON session_message_waits(interrupt_at) WHERE interrupt_at IS NOT NULL;
CREATE TABLE conversation_model_failures(
  attempt_id INTEGER PRIMARY KEY REFERENCES model_attempts(id),
  message_id INTEGER NOT NULL REFERENCES conversation_turns(message_id),
  step INTEGER NOT NULL,
  reason TEXT NOT NULL,
  repair_attempt_id INTEGER UNIQUE REFERENCES model_attempts(id) ON DELETE SET NULL);
CREATE UNIQUE INDEX conversation_model_repairs ON conversation_model_failures(message_id) WHERE repair_attempt_id IS NOT NULL;

CREATE TABLE session_participations(
 id INTEGER PRIMARY KEY,
 bot_id TEXT NOT NULL, environment_id TEXT NOT NULL, thread_id TEXT NOT NULL, person_id TEXT NOT NULL,
 state TEXT NOT NULL CHECK(state IN ('active','removed','left')),
 stopped_through INTEGER NOT NULL DEFAULT 0,
 UNIQUE(bot_id,environment_id,thread_id));
CREATE TABLE session_asks(
 person_id TEXT NOT NULL, request_id TEXT NOT NULL,
 participation_id INTEGER NOT NULL REFERENCES session_participations(id),
 request_digest TEXT NOT NULL, message_id INTEGER NOT NULL UNIQUE REFERENCES messages(id),
 PRIMARY KEY(person_id,request_id));
CREATE TABLE session_invitations(
 source_message_id INTEGER NOT NULL, step INTEGER NOT NULL,
 inviter_participation_id INTEGER NOT NULL REFERENCES session_participations(id),
 participation_id INTEGER NOT NULL REFERENCES session_participations(id),
 depth INTEGER NOT NULL CHECK(depth BETWEEN 1 AND 3),
 message_id INTEGER NOT NULL UNIQUE REFERENCES messages(id),
 PRIMARY KEY(source_message_id,step),
 FOREIGN KEY(source_message_id,step) REFERENCES conversation_steps(message_id,step));
CREATE INDEX session_invitations_inviter ON session_invitations(inviter_participation_id);
CREATE INDEX session_message_waits_participation ON session_message_waits(bot,environment,thread);
CREATE TABLE session_queue_cancellations(
 participation_id INTEGER NOT NULL REFERENCES session_participations(id), run TEXT NOT NULL,
 stop_id INTEGER NOT NULL REFERENCES journal(id),
 state TEXT NOT NULL DEFAULT 'pending' CHECK(state IN ('pending','cancelled','started','unavailable')),
 retry_at INTEGER NOT NULL DEFAULT 0,
 PRIMARY KEY(participation_id,run));
CREATE INDEX session_queue_cancellations_due ON session_queue_cancellations(retry_at) WHERE state='pending';
CREATE TABLE t3_connector(
 singleton INTEGER PRIMARY KEY CHECK(singleton=1), id TEXT NOT NULL, person_id TEXT NOT NULL,
 token_digest TEXT NOT NULL, port INTEGER NOT NULL);
CREATE TABLE t3_connected_environments(environment_id TEXT PRIMARY KEY);
CREATE TABLE t3_remote_machines(
 id TEXT PRIMARY KEY, name TEXT NOT NULL, person_id TEXT NOT NULL, token_digest TEXT NOT NULL UNIQUE);

CREATE TABLE channel_messages(
      message_id INTEGER PRIMARY KEY REFERENCES messages(id),
      event_key TEXT NOT NULL UNIQUE, scope_key TEXT NOT NULL, origin TEXT NOT NULL,
      sender_id TEXT NOT NULL, person_id TEXT NOT NULL);
CREATE INDEX channel_messages_scope ON channel_messages(scope_key,message_id DESC);
CREATE VIEW channel_tasks AS
      SELECT t.id AS task_id,c.message_id,c.scope_key FROM tasks t JOIN channel_messages c
      ON c.message_id=t.source_message_id;
CREATE TABLE channel_attachments(
      id INTEGER PRIMARY KEY, message_id INTEGER NOT NULL REFERENCES channel_messages(message_id),
      position INTEGER NOT NULL, name TEXT NOT NULL, mime_type TEXT NOT NULL, bytes BLOB NOT NULL,
      UNIQUE(message_id,position));
CREATE TABLE channel_deliveries(
      id TEXT PRIMARY KEY, source_id INTEGER NOT NULL REFERENCES channel_messages(message_id),
      reply_id INTEGER UNIQUE REFERENCES journal(id),
      operation TEXT NOT NULL, payload TEXT NOT NULL,
      state TEXT NOT NULL DEFAULT 'pending' CHECK(state IN ('pending','unknown','accepted','rejected','unsupported')),
      external_id TEXT NOT NULL DEFAULT '', next_attempt INTEGER NOT NULL DEFAULT 0, reason TEXT NOT NULL DEFAULT '');
CREATE INDEX channel_delivery_due ON channel_deliveries(next_attempt) WHERE state IN ('pending','unknown');
CREATE VIEW channel_posts AS
      SELECT d.rowid AS sequence,d.reply_id,d.external_id,d.payload,c.scope_key,m.bot_id
      FROM channel_deliveries d JOIN channel_messages c ON c.message_id=d.source_id
      JOIN messages m ON m.id=c.message_id
      WHERE d.state='accepted' AND d.external_id!=''
      AND d.operation IN ('reply','channel_send_attachment','publish_artifact');
CREATE TABLE channel_notices(
      source_id INTEGER NOT NULL REFERENCES channel_messages(message_id), reason TEXT NOT NULL,
      PRIMARY KEY(source_id,reason));
CREATE TABLE channel_artifacts(
      id TEXT PRIMARY KEY REFERENCES channel_deliveries(id),
      title TEXT NOT NULL, html TEXT NOT NULL);

CREATE TABLE local_machine_connections(
      id INTEGER PRIMARY KEY, bot_id TEXT NOT NULL, task_id INTEGER NOT NULL REFERENCES tasks(id),
      environment_id TEXT NOT NULL, thread_id TEXT NOT NULL, requested_run_id TEXT NOT NULL,
      machine_id TEXT NOT NULL, machine_owner TEXT NOT NULL, rules TEXT NOT NULL,
      status TEXT NOT NULL CHECK(status IN ('pending','approved','declined','disconnected')),
      decided_by TEXT, decided_at INTEGER);
CREATE UNIQUE INDEX local_machine_open_request
      ON local_machine_connections(bot_id,task_id,environment_id,thread_id,machine_id)
      WHERE status IN ('pending','approved');

CREATE TABLE model_attempts(
  id INTEGER PRIMARY KEY, budget_id TEXT NOT NULL,
  purpose TEXT NOT NULL, time INTEGER NOT NULL,
  message_id INTEGER REFERENCES messages(id), task_id INTEGER REFERENCES tasks(id), usage TEXT);

CREATE TABLE message_attachments(
 message_id INTEGER NOT NULL REFERENCES messages(id), attachment_id TEXT NOT NULL,
 metadata TEXT NOT NULL, payload TEXT NOT NULL, PRIMARY KEY(message_id,attachment_id));

CREATE TABLE conversation_compactions(
        id INTEGER PRIMARY KEY, bot_id TEXT NOT NULL, start_message_id INTEGER NOT NULL REFERENCES journal(id),
        end_message_id INTEGER NOT NULL REFERENCES journal(id), summary TEXT NOT NULL, original_count INTEGER NOT NULL,
        created_at INTEGER NOT NULL, created_by TEXT NOT NULL);
CREATE INDEX compactions_bot ON conversation_compactions(bot_id,id DESC);
CREATE TABLE conversation_expansion_cursors(
        id INTEGER PRIMARY KEY, bot_id TEXT NOT NULL, message_id INTEGER NOT NULL REFERENCES journal(id),
        byte_offset INTEGER NOT NULL, redaction_revision TEXT NOT NULL, end_message_id INTEGER NOT NULL,
        query_message_id INTEGER NOT NULL, query_step INTEGER NOT NULL,
        FOREIGN KEY(query_message_id,query_step) REFERENCES conversation_steps(message_id,step),
        UNIQUE(bot_id,message_id,byte_offset,redaction_revision,end_message_id,query_message_id,query_step));
CREATE VIEW compactable_messages AS
        SELECT j.id,coalesce(j.conversation_bot_id,t.bot_id) bot_id,j.kind,j.task_id,j.data,
          CASE j.kind
            WHEN 'conversation_message' THEN j.id
            WHEN 'conversation_reply' THEN j.reply_to_message_id
            ELSE t.source_message_id
          END source_message_id,
          CASE j.kind
            WHEN 'conversation_message' THEN m.text
            WHEN 'report' THEN json_extract(j.data,'$.report')
            ELSE json_extract(j.data,'$.text')
          END text
        FROM journal j LEFT JOIN messages m ON m.id=j.id LEFT JOIN tasks t ON t.id=j.task_id
        WHERE (j.conversation_bot_id IS NOT NULL AND j.kind IN ('conversation_message','conversation_reply'))
          OR (j.conversation_bot_id IS NULL AND j.kind IN ('completed','cancelled','report'));

CREATE TABLE memory_documents(
  doc_key TEXT PRIMARY KEY, scope_kind TEXT NOT NULL, owner_bot TEXT, doc_id TEXT NOT NULL,
  content TEXT NOT NULL, version INTEGER NOT NULL, updated_at INTEGER NOT NULL,
  CHECK((scope_kind='private' AND owner_bot IS NOT NULL) OR (scope_kind='shared' AND owner_bot IS NULL)));
CREATE TABLE memory_revisions(
  id INTEGER PRIMARY KEY, doc_key TEXT NOT NULL REFERENCES memory_documents(doc_key),
  version INTEGER NOT NULL, base_version INTEGER NOT NULL, author TEXT NOT NULL,
  diff_summary TEXT NOT NULL, previous_content TEXT NOT NULL, new_content TEXT NOT NULL,
  reverted_from INTEGER REFERENCES memory_revisions(id), created_at INTEGER NOT NULL, source TEXT,
  UNIQUE(doc_key,version));
CREATE INDEX memory_revisions_document ON memory_revisions(doc_key,id DESC);
CREATE TABLE automations(
  id INTEGER PRIMARY KEY, bot_id TEXT NOT NULL, kind TEXT NOT NULL CHECK(kind IN ('schedule','reminder','trigger')),
  definition TEXT NOT NULL, routing TEXT NOT NULL, status TEXT NOT NULL CHECK(status IN ('active','inactive','canceled','delivered','failed')),
  next_run_at INTEGER, created_by TEXT NOT NULL, created_at INTEGER NOT NULL, config_id TEXT, error TEXT,
  UNIQUE(bot_id,config_id));
CREATE INDEX automation_due ON automations(next_run_at) WHERE status='active' AND next_run_at IS NOT NULL;
CREATE INDEX automation_bot ON automations(bot_id,id DESC);
CREATE INDEX automation_active_bot ON automations(bot_id,id DESC) WHERE status='active';
CREATE INDEX automation_source ON automations(json_extract(definition,'$.source'))
  WHERE status='active' AND kind='trigger';
CREATE TABLE automation_firings(
  dedupe_key TEXT NOT NULL, bot_id TEXT NOT NULL, fired_at INTEGER NOT NULL, receipts TEXT NOT NULL,
  PRIMARY KEY(dedupe_key,bot_id));

CREATE TABLE git_pr_operations(
 operation_id TEXT PRIMARY KEY NOT NULL, host TEXT NOT NULL, base_repo TEXT NOT NULL,
 base_ref TEXT NOT NULL, head_repo TEXT NOT NULL, head_ref TEXT NOT NULL,
 task_id INTEGER NOT NULL REFERENCES tasks(id), bot_id TEXT NOT NULL, run TEXT NOT NULL, invocation TEXT NOT NULL,
 event_cursor INTEGER NOT NULL, status TEXT NOT NULL CHECK(status IN ('pending','created','ambiguous','failed')),
 pr_number INTEGER, url TEXT, candidates TEXT NOT NULL DEFAULT '[]');
CREATE UNIQUE INDEX unresolved_git_pr_target
 ON git_pr_operations(host,base_repo,base_ref,head_repo,head_ref) WHERE status IN ('pending','ambiguous');
CREATE INDEX git_pr_history ON git_pr_operations(task_id,host,base_repo,base_ref,head_repo,head_ref);
CREATE TABLE git_pr_watches(
 host TEXT NOT NULL, repo TEXT NOT NULL, pr_number INTEGER NOT NULL,
 task_id INTEGER NOT NULL REFERENCES tasks(id), bot_id TEXT NOT NULL, run TEXT NOT NULL,
 url TEXT NOT NULL, event_cursor INTEGER NOT NULL,
 PRIMARY KEY(host,repo,pr_number));
CREATE INDEX git_pr_watches_by_task ON git_pr_watches(task_id);
CREATE TABLE git_pr_heads(
 host TEXT NOT NULL, repo TEXT NOT NULL, pr_number INTEGER NOT NULL, event_cursor INTEGER NOT NULL,
 head_sha TEXT NOT NULL, synchronized INTEGER NOT NULL CHECK(synchronized IN (0,1)),
 PRIMARY KEY(host,repo,pr_number,event_cursor));
CREATE TABLE git_mutations(
 invocation TEXT NOT NULL, task_id INTEGER NOT NULL REFERENCES tasks(id), dedupe TEXT, result TEXT,
 PRIMARY KEY(task_id,invocation), UNIQUE(task_id,dedupe));
CREATE TABLE git_webhook_events(
 id INTEGER PRIMARY KEY, host TEXT NOT NULL, event_id TEXT NOT NULL, repo TEXT NOT NULL,
 data TEXT NOT NULL, payload_digest TEXT, UNIQUE(host,event_id), UNIQUE(host,payload_digest));
CREATE TABLE git_webhook_deliveries(
 event INTEGER NOT NULL REFERENCES git_webhook_events(id) ON DELETE CASCADE, pr_number INTEGER NOT NULL,
 PRIMARY KEY(event,pr_number));
CREATE INDEX git_events_repo ON git_webhook_events(host,repo);

CREATE TABLE inbox_decisions(
    id INTEGER PRIMARY KEY, bot_id TEXT NOT NULL, item_kind TEXT NOT NULL, item_id INTEGER NOT NULL,
    wait_id INTEGER NOT NULL, task_id INTEGER REFERENCES tasks(id),
    target_revision INTEGER NOT NULL, target_generation INTEGER NOT NULL,
    decided_by TEXT NOT NULL, decided_at INTEGER NOT NULL, decision TEXT NOT NULL,
    UNIQUE(bot_id,item_kind,item_id,wait_id));
CREATE INDEX inbox_decisions_by_bot ON inbox_decisions(bot_id,id);


CREATE TABLE session_message_sends(
  action TEXT PRIMARY KEY,
  message_id INTEGER NOT NULL REFERENCES messages(id),
  environment TEXT NOT NULL, thread TEXT NOT NULL, gateway_environment TEXT NOT NULL,
  instruction TEXT NOT NULL, interrupt_at INTEGER, step INTEGER,
  tool TEXT NOT NULL DEFAULT 'message_session', project TEXT NOT NULL DEFAULT '',
  task_session_id INTEGER REFERENCES task_sessions(id));
CREATE INDEX session_message_sends_by_message ON session_message_sends(message_id);
CREATE INDEX session_message_sends_due ON session_message_sends(interrupt_at) WHERE interrupt_at IS NOT NULL;
CREATE TABLE bot_pauses(bot TEXT PRIMARY KEY);

CREATE TRIGGER stop_terminal_pr_watches AFTER UPDATE OF state ON tasks
WHEN new.state IN ('completed','cancelled') AND old.state<>new.state
BEGIN
  DELETE FROM git_pr_watches WHERE task_id=new.id;
END;

CREATE TABLE deleted_bots(bot TEXT PRIMARY KEY);

CREATE TABLE external_mcp_connections(
 id TEXT PRIMARY KEY, person_id TEXT NOT NULL, token_digest TEXT UNIQUE
);
CREATE TABLE external_mcp_allowed_bots(
 connection_id TEXT NOT NULL REFERENCES external_mcp_connections(id), bot_id TEXT NOT NULL,
 PRIMARY KEY(connection_id,bot_id)
);
CREATE TABLE external_mcp_receipts(
 connection_id TEXT NOT NULL REFERENCES external_mcp_connections(id), request_id TEXT NOT NULL,
 request_digest TEXT NOT NULL, message_id INTEGER NOT NULL UNIQUE REFERENCES messages(id),
 PRIMARY KEY(connection_id,request_id)
);

CREATE TABLE managed_web_users(
 person TEXT PRIMARY KEY, verifier TEXT NOT NULL,
 admin INTEGER NOT NULL CHECK(admin IN (0,1)), revoked INTEGER NOT NULL CHECK(revoked IN (0,1))
) WITHOUT ROWID;
CREATE TABLE managed_web_pending(
 person TEXT PRIMARY KEY, verifier TEXT NOT NULL, expires_at INTEGER NOT NULL
) WITHOUT ROWID;
)SQL";
    if (sqlite3_exec(db, schema, nullptr, nullptr, nullptr) != SQLITE_OK) throw StorageError(db);
}
}

void Database::openSchema() {
    exec("PRAGMA foreign_keys=ON");
    exec("PRAGMA synchronous=FULL");
    const auto format = [&] {
        auto row = query("SELECT application_id,user_version FROM pragma_application_id(),pragma_user_version()");
        row.next();
        return std::pair{row.number(0), row.number(1)};
    };
    constexpr std::pair current{applicationId, schemaVersion};
    if (format() != current) {
        Transaction initialize(db);
        const auto existing = format();
        if (existing != current) {
            if (existing != std::pair<Id, Id>{} || query("SELECT 1 FROM sqlite_schema LIMIT 1").next())
                throw Conflict("Cannot open this database (schema version " + std::to_string(existing.second) +
                               "). This build requires a Flock database at schema version " + std::to_string(schemaVersion) +
                               ". Use --home with a new state directory.");
            applySchema(db);
            exec(("PRAGMA application_id=" + std::to_string(applicationId)).c_str());
            exec(("PRAGMA user_version=" + std::to_string(schemaVersion)).c_str());
        }
        initialize.commit();
    }
    exec("PRAGMA journal_mode=WAL");
    // Open the WAL now so a read-only peer can use a freshly initialized database.
    exec("PRAGMA user_version");
}
}
