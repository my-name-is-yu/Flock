export const sessionEndLabels = {
  completed: 'Done', cancelled: 'Cancelled', failed: 'Failed',
  interrupted: 'Interrupted', unknown: 'Unknown', ended: 'Ended',
};
export const stateLabels = {
  ...sessionEndLabels,
  queued: 'Queued', running: 'Working', waiting: 'Waiting for you',
  idle: 'Idle', thinking: 'Thinking', working: 'Working', paused: 'Paused',
};
export const pendingKindLabels = {
  protected_input: 'Secret needed',
  policy_approval: 'Approval needed',
};
// What a person's response to a pending item did.
export const decisionLabels = {
  deny: 'Denied', supply: 'Secret saved',
  allow_once: 'Allowed once', always_allow: 'Allowed for this Flock',
  allow_next_time: 'Allow rule saved for this Flock',
};
// Confirms what the response will do, so the person isn't left with a bare "Done".
export const decisionConfirmations = {
  allow_once: () => 'Allowed once.',
  always_allow: () => 'Allowed and saved as a rule for this Flock.',
  allow_next_time: () => 'Allow rule saved for this Flock.',
  deny: () => 'Denied.',
  supply: () => 'Secret saved.',
};
// What to tell the person when the server refuses a message or a response, by error code.
export const responseErrors = {
  invalid_text: 'Check the message and its length.',
  invalid_input: 'Check your response and try again.',
  message_conflict: 'A message was already recorded for this submission. Check the conversation.',
  operation_conflict: 'Flock already processed this action or the pending request changed.',
  decision_conflict: 'Flock could not apply your response. Check it and try again.',
  request_changed: 'The request changed. Review the current request before responding again.',
  already_closed: 'This request was already answered or closed.',
  access_denied: 'You don’t have permission to respond to this request.',
  bot_not_found: 'Bot not found.',
  bot_paused: 'This Bot is paused.',
};
