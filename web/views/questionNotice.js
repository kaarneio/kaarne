// SPDX-License-Identifier: AGPL-3.0-or-later
// The ONE definition of "this Inbox thread is the daemon's
// question notice". Pure, no import: the Threads list (inbox.js, inboxTenant.js) folds these threads into one line, and
// the attention derivation (boardAttention.js) leaves them out of "Messages" — both read this rule, so the two
// can never disagree.
//
// The daemon's Question router opens one Inbox thread per tier-3 question (ToolsWork.cpp route_questions ->
// Storage::tell_user_once -> create_daemon_thread_once). The row the feed serves for such a thread (GET /api/inbox,
// ApiRoutes.cpp add_thread_sender_fields; the sender reads "daemon · Question router"):
//   senderRole   'daemon'            (kThreadSenderDaemon; the thread has no session, so no live join overrides it)
//   senderTitle  'Question router'   (the sender_title tell_user_once is given; the Budget, Flow engine and Daemon
//                                     notices carry another title)
//   originSessionId / originTaskId  null; senderDeleted false; lastMessageDirection 'agent_to_user'
//   lastMessageText  '... . Question <32 hex> -- rule on it on the Questions page ...'
//                    ('For your information, ... Question <32 hex>.' for the told-only variant)
// The question id is the LAST "Question <32 hex>" in the text (the title the daemon quotes comes first).

export const NOTICE_SENDER_ROLE = 'daemon';
export const NOTICE_SENDER_TITLE = 'Question router';
const NOTICE_QUESTION_RE = /\bQuestion ([0-9a-f]{32})\b/g;

// Is this thread a question notice of the daemon? The sender fields and the missing origin session decide; the question
// id in the text is read separately (questionNoticeId), so a notice whose text cannot be read is still a notice.
export function isQuestionNotice(thread) {
  return thread?.senderRole === NOTICE_SENDER_ROLE && thread?.senderTitle === NOTICE_SENDER_TITLE && !thread?.originSessionId;
}

// The 32-hex id of the question a notice is about, or null when its text does not name one.
export function questionNoticeId(thread) {
  const ids = [...String(thread?.lastMessageText ?? '').matchAll(NOTICE_QUESTION_RE)];
  return ids.length ? ids[ids.length - 1][1] : null;
}
