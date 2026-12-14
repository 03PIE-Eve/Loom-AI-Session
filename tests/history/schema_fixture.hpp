#pragma once

#define LOOM_TEST_REMOVE_GOALS_SQL "DROP TABLE goal_rounds; DROP TABLE conversation_goals;"
#define LOOM_TEST_REMOVE_REMINDERS_SQL LOOM_TEST_REMOVE_GOALS_SQL "DROP TABLE reminder_inbox; DROP TABLE reminder_identity;"

// Remove the catalog and subsequent additions before constructing an older database.
#define LOOM_TEST_REMOVE_WORKSPACES_SQL \
    LOOM_TEST_REMOVE_REMINDERS_SQL \
    "DROP TRIGGER IF EXISTS expire_plan_review_on_conversation_scope_v1; DROP TRIGGER IF EXISTS expire_plan_review_on_run_v1;" \
    "DROP TRIGGER IF EXISTS expire_user_question_on_conversation_scope_v1;" \
    "DROP TRIGGER IF EXISTS revoke_workflow_on_conversation_scope_v1;" \
    "DROP TRIGGER IF EXISTS revoke_template_schedule_on_conversation_scope_v1;" \
    "DROP TRIGGER IF EXISTS revoke_team_text_on_conversation_scope_v1; DROP TRIGGER IF EXISTS reject_team_text_retry_v1;" \
    "DROP INDEX workspace_conversations; DROP INDEX task_runs;" \
    "ALTER TABLE conversations DROP COLUMN workspace;" \
    "ALTER TABLE first_submissions DROP COLUMN initial_workspace; DROP TABLE workspaces;"
