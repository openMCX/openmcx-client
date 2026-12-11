//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

// Private call services of the MCPTT client: call-back, remotely initiated private and group calls, private call
// transfer (announced and unannounced) and forwarding, requesting and handling side.
//
// Specifications: TS 24.379 V19.7.0 (Rel-19), RFC 5359.

#include "client.hpp"

namespace mcx {

//------------------------------------------------------------------------------
// Helper: send a private call service request or response (the mcptt-info <anyExt> service elements) to a target
// MCPTT user by SIP MESSAGE, as TS 24.379 clause 11.1.5.2.1, clause 11.1.7.2.1, clause 11.1.8.2.1 and
// clause 11.1.9.2.1 describe it; done receives the final response.
void Client::send_service_message(const std::string &target, McpttInfo info,
                                  std::function<void(const SipResponse &)> done) {
  info.client_id = client_id();
  const auto boundary = "mcx-" + random_id();
  const auto body =
      multipart_body({info_parts(info).front(), {resource_lists_mime, private_call_resource_list(target)}}, boundary);
  sip_.request(
      "MESSAGE", service(), "multipart/mixed; boundary=" + boundary, body,
      {{"P-Preferred-Service", mcptt_icsi},
       {"Accept-Contact", "*;+g.3gpp.mcptt;require;explicit"},
       {"Accept-Contact", "*;+g.3gpp.icsi-ref=\"urn%3Aurn-7%3A3gpp-service.ims.icsi.mcptt\";require;explicit"}},
      [this, done](const SipResponse &response) {
        if (response.status_code < 200) return;
        status_["last_service_result"] = {{"status", response.status_code},
                                          {"warning", std::string(get_header(response.headers, "Warning"))}};
        if (done) done(response);
      });
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.5.2.2, clause 11.1.7.2.2, clause 11.1.8.2.2 and clause 11.1.9.2.2: report the outcome of
// the call placed for a remote, transfer or forwarding request once (success on 18x or 2xx).
void Client::report_followup(bool success) {
  if (!followup_ || followup_->reported) return;
  followup_->reported = true;
  next_call_priority_.clear();
  remote_call_affiliation_.reset(); // TS 24.379 clause 10.1.1.2.1.1 p5: nothing left to re-initiate
  // The call request of the follow-up, prepared in private_call_service_request (and consumed by private_call_parts
  // when the call is placed): when the follow-up ends without its call placed (the client busy, the call refused
  // locally), none of it may go with the user's next call. TS 24.379 clause 11.1.1.2.1.1: <call-transfer-ind> (14A) b)
  // ii) B)), <call-forwarding-ind>, the incremented <forwarding-sequence-number> and the forwarding lists (14C) a1),
  // b), c), e) ii) B) to D)), the Replaces header field (14) b1)) and the Priv-Answer-Mode (14A) a), 14C) a)) belong
  // to the call placed "upon accepting a request to perform a private call transfer or a private call forwarding"
  // (clauses 11.1.8.2.2 4), 11.1.9.2.2 3), 4)); a call "upon a request from an MCPTT user" carries 14B) a)
  // <forwarding-sequence-number> 0 and none of them.
  next_call_service_.clear();
  next_call_replaces_.clear();
  next_priv_answer_mode_.clear();
  next_forwarding_lists_.reset();
  const auto followup = *followup_;
  service_outcomes_[followup.kind] = success ? "success" : "fail";

  // TS 24.379 clause 11.1.8.2.2: a failed transfer leaves the transferred user in its call with the requester.
  if (followup.kind == "transfer" && !success && transfer_kept_ && held_) {
    if (!dialog_.empty()) end_transfer_call();
    resume_call(std::move(*held_));
    held_.reset();
    transfer_kept_ = false;
    event("transferred_call_resumed", {{"dialog", dialog_}});
  }
  // TS 24.379 clause 11.1.7.2.2 NOTE: no report when the requester itself was called successfully.
  if (followup.kind == "remote" && success && followup.requester == followup.target) return;
  McpttInfo info;
  if (followup.kind == "remote-group") {
    // TS 24.379 clause 10.1.5.2.2 step 1e: <mcptt-request-uri> names the group that was called.
    info.request_uri = followup.target;
    info.service = {{"response-type", "remotely-initiated-group-call-response"},
                    {"remotely-initiated-call-outcome", success ? "success" : "fail"}};
    send_service_message(followup.requester, info);
    return;
  }
  info.called_party = followup.target;
  if (followup.kind == "remote")
    info.service = {{"response-type", "remotely-initiated-private-call-response"},
                    {"remotely-initiated-call-outcome", success ? "success" : "fail"}};
  else if (followup.kind == "transfer")
    info.service = {{"response-type", "transfer-private-call-response"},
                    {"transfer-call-outcome", success ? "success" : "fail"}};
  else
    info.service = {{"response-type", "forward-private-call-response"},
                    {"forwarding-call-outcome", success ? "success" : "fail"}};
  send_service_message(followup.requester, info);
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.5.2.2 (call-back), clause 10.1.5.2.2 and clause 11.1.7.2.2 (remotely initiated calls),
// clause 11.1.8.2.2 (transfer) and clause 11.1.9.2.2 (forwarding): the target client handles a private call service
// request, or the requesting client a response (clause 11.1.5.2.1, clause 11.1.8.2.1).
void Client::service_message(const McpttInfo &info) {
  const auto type =
      info.service.contains("request-type") ? info.service.at("request-type") : info.service.at("response-type");
  const auto from = info.calling_user;
  McpttInfo reply;
  if (type == "private-call-call-back-request") {
    pccb_target_[from] = {{"state", "PCCB-R2: private-call-pending"},
                          {"urgency", info.service.contains("urgency-ind") ? info.service.at("urgency-ind") : "normal"},
                          {"time", info.service.contains("time-of-request") ? info.service.at("time-of-request") : ""}};
    reply.service = {{"response-type", "private-call-call-back-response"}};
    send_service_message(from, reply);
  } else if (type == "private-call-call-back-cancel-request") {
    pccb_target_.erase(from);
    reply.service = {{"response-type", "private-call-call-back-cancel-response"}};
    send_service_message(from, reply);
  } else if (type == "private-call-call-back-response") {
    if (pccb_requesting_.value(from, "") == "PCCB-I2: confirm-pending") pccb_requesting_[from] = "PCCB-I3: confirmed";
  } else if (type == "private-call-call-back-cancel-response") {
    if (pccb_requesting_.value(from, "") == "PCCB-I4: cancel-pending") pccb_requesting_.erase(from);
  } else if (type == "group-selection-change-request") {
    selection_requested(mcptt_service, info); // TS 24.379 clause 10.1.4.2.2
  } else if (type == "group-selection-change-response") {
    selection_outcome(mcptt_service, info); // TS 24.379 clause 10.1.4.2.1
  } else if (type == "remotely-initiated-group-call-request") {
    remote_group_call_request(info, from);
  } else if (type == "remotely-initiated-private-call-request" || type == "transfer-private-call-request" ||
             type == "forward-private-call-request") {
    private_call_service_request(info, type, from);
  } else {
    service_response_received(info, type);
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.5.2.2: place a group call to the requested group and report the outcome.
void Client::remote_group_call_request(const McpttInfo &info, const std::string &from) {
  const auto group = info.calling_group;
  const bool notify =
      !(info.service.contains("notify-remote-user") && info.service.at("notify-remote-user") == "false");
  remote_call_affiliation_.reset();
  followup_ = ServiceFollowup{"remote-group", from, group};
  next_call_priority_ =
      info.service.contains("ric-app-level-priority") ? info.service.at("ric-app-level-priority") : "";
  followup_->priority = next_call_priority_;
  event("group_remote_init_request",
        {{"from", from}, {"group", group}, {"notify", notify}, {"priority", next_call_priority_}});
  // The lab configures one group per client; a request for another group cannot be placed here.
  if (group != this->group() || !call_idle() || !affiliated_) {
    report_followup(false);
    return;
  }
  schedule_after(0, [this] { place_remote_group_call(); });
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.5.2.2 2) (clause 10.1.1.2.1.1, or 3) clause 10.1.1.2.2.1 over the pre-established session):
// the group call of the remotely initiated group call request, its INVITE (REFER) with
// <remotely-initiated-call-request-ind> "true" (clause 10.1.1.2.1.1 14) g), invite_group_call); clause 10.1.1.2.1.1
// p5 4): the same call initiated again once affiliated.
void Client::place_remote_group_call() {
  if (!followup_ || followup_->reported || followup_->kind != "remote-group") return;
  if (!call_idle()) {
    report_followup(false);
    return;
  }
  try {
    followup_->placed = true;
    next_call_priority_ = followup_->priority;
    command("call");
  } catch (const std::exception &error) {
    failure(error.what());
    report_followup(false);
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.1.2.1.1 p5: "On receiving a SIP 403 (Forbidden) response with the warning text set to "120 user
// is not affiliated to this group" in a Warning header field as specified in clause 4.4 and the SIP INVITE request was
// sent with <remotely-initiated-call-request-ind> element set to "true", then the MCPTT client: 1) shall invoke the
// procedures of clause 9.2.1.2 to affiliate the MCPTT user to the targeted MCPTT group". The PUBLISH of clause 9.2.1.2
// (affiliate(): the group of interest, a new <p-id>) is sent whatever the client believed of its affiliation: the
// server has just said the user is not affiliated. Its <p-id> names the NOTIFY of 3) (clause 9.2.1.3, the subscription
// in force). No NOTIFY in time: the procedure did not succeed (2) A)).
void Client::remote_call_affiliate(const std::string &group) {
  if (!followup_ || followup_->reported || followup_->kind != "remote-group") return;
  // The targeted group is the selected one (remote_group_call_request); affiliate() publishes the groups of interest.
  if (!authorized_ || group != this->group()) {
    report_followup(false);
    return;
  }
  desired_affiliation_ = true;
  left_selected_ = false;
  const auto before = mcptt_sent_pid_;
  mcptt_sent_pid_.clear();
  affiliate();
  if (mcptt_sent_pid_.empty()) { // no PUBLISH could be sent: 2) A)
    mcptt_sent_pid_ = before;
    report_followup(false);
    return;
  }
  remote_call_affiliation_ = RemoteCallAffiliation{group, mcptt_sent_pid_};
  event("remote_call_affiliation", {{"group", group}, {"p_id", mcptt_sent_pid_}});
  schedule_after(remote_call_affiliation_wait_ms, [this, pid = mcptt_sent_pid_] {
    if (remote_call_affiliation_ && remote_call_affiliation_->p_id == pid) remote_call_affiliation_outcome(pid, false, false);
  });
}

//------------------------------------------------------------------------------
// TS 24.379 clause 10.1.1.2.1.1 p5 2) and 3): the outcome of the affiliation asked for in 1). published false: the
// PUBLISH refused (or no NOTIFY came): "2) if the procedures of clause 9.2.1.2 were not successful: A) shall skip the
// rest of the steps of the present clause". Otherwise the NOTIFY with the PUBLISH's <p-id>: "3) [...] A) [...] shall
// determine if the per user affiliation information indicates that the MCPTT user is affiliated; and B) if [it]
// indicates that the MCPTT user is not affiliated to the targeted MCPTT group, shall skip the rest of the steps of the
// present clause; and 4) shall re-initiate the establishing of the session using the procedure defined in the present
// clause". A skipped rest is the failure of the remotely initiated call (clause 10.1.5.2.2: the response "fail").
void Client::remote_call_affiliation_outcome(const std::string &publication_id, bool published, bool group_affiliated) {
  if (!remote_call_affiliation_) return;
  if (published && publication_id != remote_call_affiliation_->p_id) return; // the NOTIFY of another PUBLISH
  remote_call_affiliation_.reset();
  event("remote_call_affiliation_outcome", {{"published", published}, {"affiliated", group_affiliated}});
  if (!published || !group_affiliated) {
    report_followup(false);
    return;
  }
  schedule([this] { place_remote_group_call(); });
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.7.2.2 (remotely initiated), clause 11.1.8.2.2 (transfer) and clause 11.1.9.2.2
// (forwarding): the target client places the requested private call and reports the outcome.
void Client::private_call_service_request(const McpttInfo &info, const std::string &type, const std::string &from) {
  const bool forward = type == "forward-private-call-request";
  const auto target = forward ? info.service.at("forwarding-target-id") : info.called_party;
  if (target.empty()) return;
  // TS 24.379 clause 11.1.8.2.2 (clauses 11.1.7.2.2 and 11.1.9.2.2 the same): a 480 "175 call is forwarded" to the
  // call placed for a transfer, remote or forwarding request is a success. The participating function sends that 480
  // with the forwarding request of the call (clause 11.1.1.3.2 4) b) to d), 6) b) to d)), whose
  // <forwarded-by-mcptt-id> is the called user (clause 6.3.2.6 1) c) i) D)); the request may come first and replaces
  // the follow-up below: the pending one is reported now.
  if (forward && followup_ && !followup_->reported && info.service.contains("forwarded-by-mcptt-id") &&
      info.service.at("forwarded-by-mcptt-id") == followup_->target)
    report_followup(true);
  // TS 24.379 clause 11.1.1.2.1.1 (480 "175 call is forwarded" 1)), clause 11.1.1.2.2.1 the same: "if the MCPTT
  // client receives a SIP MESSAGE request for forwarding private call within a time decided by the client
  // implementation, the MCPTT client shall follow the actions specified in clause 11.1.9.2.2": the wait ends.
  if (forward) {
    forwarding_request_by_ = info.service.contains("forwarded-by-mcptt-id") ? info.service.at("forwarded-by-mcptt-id") : "";
    if (forwarding_request_by_.empty())
      forwarding_waits_.clear();
    else
      forwarding_waits_.erase(forwarding_request_by_);
  }
  std::string mode = "auto";
  if (type == "remotely-initiated-private-call-request") {
    const auto ric = info.service.contains("ric-commencement-mode") ? info.service.at("ric-commencement-mode") : "";
    mode = ric == "force-auto-mode" ? "force-auto" : ric == "manual-mode" ? "manual" : "auto";
  }
  followup_ = ServiceFollowup{type.starts_with("remotely") ? "remote"
                              : forward                    ? "forward"
                                                           : "transfer",
                              forward ? info.service.at("forwarded-by-mcptt-id") : from, target};
  next_call_service_.clear();
  next_call_priority_ =
      type == "remotely-initiated-private-call-request" && info.service.contains("ric-app-level-priority")
          ? info.service.at("ric-app-level-priority")
          : "";
  if (type == "transfer-private-call-request") next_call_service_["call-transfer-ind"] = "true";
  next_call_replaces_ = type == "transfer-private-call-request" && info.service.contains("replaces-header-value")
                            ? info.service.at("replaces-header-value")
                            : "";
  if (forward) {
    next_call_service_["call-forwarding-ind"] = "true";
    // TS 24.379 clause 11.1.1.2.1.1 14C) a1): "shall increment <forwarding-sequence-number>" of the forwarded call.
    next_call_service_["forwarding-sequence-number"] = std::to_string(private_forwarding_sequence_ + 1);
    // 14C) b) ("immediate") and c) ("no-answer", "manual-input"): append to the lists of the forwarded call (the
    // cache of 14C) d)) an entry with the MCPTT ID of the forwarded MCPTT user, read as the user whose call is
    // forwarded (the <forwarded-by-mcptt-id>, clause 6.3.2.6 1) c) i) D)), and in its <anyExt> the sequence number
    // (b) i), c) i)) and the request's <forwarded-by-mcptt-id>, <forwarded-by-functional-alias>,
    // <forwarding-target-orig-id>, <forwarding-target-is-functional-alias>, <forwarding-target-id> (b) ii) to vi),
    // c) ii) to vi)) and, for the other list, <forwarding-reason> (c) vii)), each if present. Clause 11.1.1.2.2.1 8)
    // c) ii) E), F) the same over the pre-established session.
    const auto reason = info.service.contains("forwarding-reason") ? info.service.at("forwarding-reason") : "";
    auto lists = forwarding_lists_;
    std::string ext = "<forwarding-sequence-number>" + next_call_service_["forwarding-sequence-number"] +
                      "</forwarding-sequence-number>";
    for (const char *name : {"forwarded-by-mcptt-id", "forwarded-by-functional-alias", "forwarding-target-orig-id",
                             "forwarding-target-is-functional-alias", "forwarding-target-id"})
      if (const auto value = info.service.find(name); value != info.service.end())
        ext += std::string("<") + name + ">" + xml_escape(value->second) + "</" + name + ">";
    if (reason == "no-answer" || reason == "manual-input")
      ext += "<forwarding-reason>" + reason + "</forwarding-reason>";
    const auto entry = "<entry><uri-entry>" + xml_escape(info.service.at("forwarded-by-mcptt-id")) +
                       "</uri-entry><anyExt>" + ext + "</anyExt></entry>";
    if (reason == "immediate")
      lists.immediate.push_back(entry);
    else if (reason == "no-answer" || reason == "manual-input")
      lists.other.push_back(entry);
    next_forwarding_lists_ = lists;
  }
  // TS 24.379 clause 11.1.1.2.1.1 14A) a), 14C) a): Priv-Answer-Mode with the answer mode of the call transferred
  // (the transferred user's current call) or forwarded (this user's call to the forwarding user).
  next_priv_answer_mode_ = type == "remotely-initiated-private-call-request" ? "" : private_answer_mode_;
  // TS 24.379 clause 11.1.7.2.2: 1) with <notify-remote-user> "true" the user may be told of the request; 3) a) i), 4)
  // a) i) with "false" it shall not be, and 3) a) ii), 4) a) ii) the call it asks for is placed without any indication
  // that its origination is in progress.
  const bool silent = type == "remotely-initiated-private-call-request" &&
                      info.service.contains("notify-remote-user") && info.service.at("notify-remote-user") == "false";
  if (!silent) event("private_service_request", {{"type", type}, {"from", from}, {"target", target}});
  if (forward) {
    status_["last_forwarding"] = {
        {"by", info.service.at("forwarded-by-mcptt-id")},
        {"target", target},
        {"reason", info.service.contains("forwarding-reason") ? info.service.at("forwarding-reason") : ""},
        {"kms_uri", info.private_call_kms_uri}};
    forwarded_kms_ = {target, info.private_call_kms_uri};
    forwarded_kms_source_ = "forwarding-request";
  }
  // TS 24.379 clause 11.1.8.2.2: the transferred user keeps its call with the requester while it calls the target.
  // The requester ends that call once the transfer succeeds (clause 11.1.8.2.1), and on failure it goes on.
  if (type == "transfer-private-call-request" && !call_idle() && call_type_ == "private" && !held_) {
    held_ = suspend_call();
    transfer_kept_ = true;
    event("transferred_call_kept", {{"dialog", held_->dialog}, {"requester", held_->private_peer}});
  }
  // TS 24.379 clause 11.1.1.2.1.1 14C) e) ii) F) (forwarding): "if the <forwarding-target-is-functional-alias> element
  // [...] of the incoming SIP MESSAGE request, is present and has a value of "true", shall include a
  // <called-functional-alias-URI> element [...] set to the value of the <forwarding-target-orig-id> element [...] of the
  // incoming SIP MESSAGE request"; 14) c) ii) D) (any call placed for an incoming MESSAGE request): "if the
  // <called-functional-alias-URI> element [...] of the incoming SIP MESSAGE request, is present, shall include a
  // <called-functional-alias-URI> element [...] set to [its] value". Clause 11.1.1.2.2.1 8) c) ii) G) VI) and D) II)
  // the same over the pre-established session.
  std::string called_alias = info.called_functional_alias;
  if (forward && info.service.contains("forwarding-target-is-functional-alias") &&
      info.service.at("forwarding-target-is-functional-alias") == "true" &&
      info.service.contains("forwarding-target-orig-id"))
    called_alias = info.service.at("forwarding-target-orig-id");
  schedule_after(forward ? 500 : 0, [this, target, mode, called_alias, silent] {
    if (!call_idle()) {
      report_followup(false);
      return;
    }
    try {
      if (followup_) followup_->placed = true;
      pending_called_alias_ = called_alias;
      next_call_silent_ = silent;
      place_call([&] { private_call(target + " " + mode); });
    } catch (const std::exception &error) {
      next_call_silent_ = false;
      pending_called_alias_.clear();
      failure(error.what());
      report_followup(false);
    }
  });
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.1.2.1.1 (on-demand) and clause 11.1.1.2.2.1 (over the pre-established session): "On receiving
// of a SIP 480 (Temporarily Unavailable) response including warning text set to "175 call is forwarded" shall: 1) if
// the MCPTT client receives a SIP MESSAGE request for forwarding private call within a time decided by the client
// implementation, [...] follow the actions specified in clause 11.1.9.2.2; 2) if the MCPTT client does not receive [one]
// within a time decided by the client implementation, [...] shall generate a SIP MESSAGE request [...]: a) [the MCPTT
// ICSI in] a P-Preferred-Service header field; b) [its] Accept-Contact header field [...] "require" and "explicit"; [...]
// d) [...] application/resource-lists+xml MIME body [with] the MCPTT ID that was previously called; and e) [...]
// <anyExt> element containing: A) the <response-type> element set to a value of "forwarding-private-call-response"; and
// B) a <forwarding-call-outcome> element set to a value of "fail"; 3) shall set the Request-URI to the public service
// identity identifying the participating MCPTT function serving the MCPTT user; and 4) shall send the SIP MESSAGE".
// The time is mcptt.forwarding_request_wait_ms (default 3 s: the participating function sends the forwarding request
// with the 480, clause 11.1.1.3.2 4), 6)); each 480 has its own wait. The <response-type> value is the one annex F.1.2
// enumerates ("forward-private-call-response"; the procedure's "forwarding-private-call-response" is not a value of
// the schema), as the responses of clause 11.1.9.2.2 have it. A forwarding request that came before the 480 (its
// <forwarded-by-mcptt-id> the called user, clause 6.3.2.6 1) c) i) D)) leaves nothing to wait for.
void Client::await_forwarding_request(const std::string &target) {
  if (target.empty()) return;
  if (forwarding_request_by_ == target) {
    forwarding_request_by_.clear();
    return;
  }
  const auto wait = ++forwarding_wait_;
  forwarding_waits_[target] = wait;
  const auto delay = cfg_.at("mcptt").value("forwarding_request_wait_ms", std::uint64_t{3000});
  event("private_call_forwarding_wait", {{"target", target}, {"ms", delay}});
  schedule_after(delay, [this, wait, target] {
    const auto pending = forwarding_waits_.find(target);
    if (pending == forwarding_waits_.end() || pending->second != wait) return;
    forwarding_waits_.erase(pending);
    McpttInfo info;
    info.service = {{"response-type", "forward-private-call-response"}, {"forwarding-call-outcome", "fail"}};
    send_service_message(target, info);
    event("private_call_forwarding_timeout", {{"target", target}});
  });
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.1.2.1.1 14C) e) ii) C), D) and clause 11.1.1.2.2.1 8) c) ii) G) III), IV): the MCPTT-Info of
// a forwarded call has, in its <anyExt>, the <forwarding-immediate-list> and the <forwarding-other-list> (annex F.1.2
// mcpttIdListType, possibly without an <entry>).
void Client::add_forwarding_lists(std::vector<BodyPart> &parts, const ForwardingLists &lists) {
  for (auto &part : parts) {
    if (part.content_type != mcptt_mime) continue;
    const auto at = part.body.rfind("</anyExt>");
    if (at == std::string::npos) throw std::runtime_error("forwarded call information without <anyExt>");
    std::string added = "<forwarding-immediate-list>";
    for (const auto &entry : lists.immediate) added += entry;
    added += "</forwarding-immediate-list><forwarding-other-list>";
    for (const auto &entry : lists.other) added += entry;
    added += "</forwarding-other-list>";
    part.body.insert(at, added);
    return;
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.5.2.3: "Upon sending a SIP 200 (OK) response to the request for establishment of a private
// call [...], if the "PCCB requesting client entry" of the target MCPTT user contains [...] "PCCB-I3: confirmed", then
// the requesting MCPTT client shall set [...] "PCCB-I1: no-call-back" and shall delete the "PCCB requesting client
// entry"". Called as the 200 (OK) to the private call is sent: at once (automatic commencement) or on the user's
// answer (manual commencement).
void Client::callback_call_answered() {
  if (call_type_ != "private" || private_peer_.empty()) return;
  if (pccb_requesting_.value(private_peer_, "") == "PCCB-I3: confirmed") pccb_requesting_.erase(private_peer_);
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.5.2.1 and clause 11.1.8.2.1: the requesting client receives the response to its own
// request. Responses to our own requests: record the outcome for the user.
void Client::service_response_received(const McpttInfo &info, const std::string &type) {
  for (const auto *key : {"remotely-initiated-call-outcome", "transfer-call-outcome", "forwarding-call-outcome"})
    if (info.service.contains(key)) service_outcomes_[type] = info.service.at(key);
  // TS 24.379 clause 11.1.9.2.1 (on the response) step 2: "should indicate to the requesting MCPTT user the success
  // or failure of the sent private call forwarding request".
  if (type == "forward-private-call-response" && info.service.contains("forwarding-call-outcome")) {
    status_["last_forwarding_request"]["state"] = info.service.at("forwarding-call-outcome");
    event("private_call_forwarding_result", {{"outcome", info.service.at("forwarding-call-outcome")}});
  }
  // TS 24.379 clause 11.1.8.2.1: a successful transfer ends the requester's call with the transferred user.
  const bool transferred = type == "transfer-private-call-response" && info.service.contains("transfer-call-outcome") &&
                           info.service.at("transfer-call-outcome") == "success";
  if (transferred && !announced_target_.empty()) {
    // TS 24.379 clause 11.1.8.2.1 (on the response) step 2a: an announced transfer ends the call with the transferred
    // user (unless it has already left it) and, below, the call with the target.
    if (held_) {
      const auto held = std::move(*held_);
      held_.reset();
      end_held_call(held);
    }
    announced_target_.clear();
    announced_replaces_.clear();
    announced_existing_.reset();
    status_["announced_transfer"]["state"] = "completed";
  }
  if (transferred && !dialog_.empty() && call_type_ == "private") {
    event("transferred_call_ended", {{"dialog", dialog_}});
    end_transfer_call();
  }
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.8.2.3: announced private call transfer, requesting side:
//   transfer <target> announced: hold the call (RFC 5359 section 2.1) and call the target
//   transfer <target> complete:  ask the held user to call the target, replacing our call
//   transfer <target> cancel:    end the call with the target and resume the held call
// "transfer <held user> announced" during an announced transfer is step 3, the requesting user already in a call with
// the target (announce_to_held).
void Client::announced_transfer(const std::string &target, const std::string &action) {
  require_profile({"allow-call-transfer"});
  if (action == "announced" && held_ && !transfer_kept_ && !announced_target_.empty() &&
      target == held_->private_peer) {
    announce_to_held();
    return;
  }
  if (action == "announced") {
    if (held_) throw std::runtime_error("an announced transfer is already in progress");
    if (call_type_ != "private" || private_peer_.empty() || status_.value("call_state", "") != "active" || !remote_)
      throw std::runtime_error("an announced transfer requires an active private call");
    if (target == private_peer_ || target == user()) throw std::runtime_error("transfer target must be a third user");
    auto media = call_reinvite_offer();
    media.direction = "sendonly";
    McpttInfo hold;
    hold.session_type = "private";
    sip_.reinvite(call_reinvite_dialog(), media, info_parts(hold), [this, target, dialog = dialog_](const SipResponse &response) {
      if (response.status_code < 200) return;
      if (response.status_code >= 300 || dialog != dialog_) {
        failure("hold for announced transfer: " + std::to_string(response.status_code));
        return;
      }
      schedule([this, target, dialog] {
        if (dialog != dialog_) return;
        held_ = suspend_call();
        announced_target_ = target;
        announced_replaces_.clear();
        status_["announced_transfer"] = {
            {"state", "calling-target"}, {"target", target}, {"transferred", held_->private_peer}};
        event("private_call_held", {{"dialog", dialog}, {"transferred", held_->private_peer}});
        next_call_service_ = {{"transfer-announced-ind", "true"}};
        try {
          place_call([&] { private_call(target + " auto"); });
        } catch (const std::exception &error) {
          next_call_service_.clear(); // a call not placed: its <transfer-announced-ind> not left for the next call
          failure(error.what());
          resume_held();
        }
      });
    });
    return;
  }
  if (!held_ || target != announced_target_) throw std::runtime_error("no announced transfer to that target");
  if (action == "cancel" && announced_existing_) {
    // Step 3 has no cancel of its own: the call with the target was established before this announcement and is not
    // ended (step 2 e) ends only the call step 2 a) placed). The announcement is withdrawn: the roles swap back.
    swap_held_call(std::move(*announced_existing_), "cancelled");
    return;
  }
  if (action == "cancel") {
    resume_held();
    return;
  }
  // TS 24.379 clause 11.1.8.2.3 step 2d: without a <replaces-header-value> the call with the target ends first.
  if (announced_replaces_.empty() && !dialog_.empty()) end_transfer_call();
  McpttInfo info;
  info.called_party = target;
  info.call_to_functional_alias = false;
  info.service = {{"request-type", "transfer-private-call-request"}};
  if (!announced_replaces_.empty()) info.service["replaces-header-value"] = announced_replaces_;
  status_["announced_transfer"]["state"] = "transfer-requested";
  send_service_message(held_->private_peer, info);
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.8.2.3 step 3, the requesting user already in a call with the target: during an announced
// transfer of the held user to the user of the current call, the transfer of the current call's user to the held
// user (this client's only other call). Step 1: the current call put on hold (RFC 5359 section 2.1, as for step 2).
// Step 3 a), b): a re-INVITE in the held call (in the session's dialog for a call over the pre-established session,
// call_reinvite_dialog) with <transfer-announced-ind> "true" (i)) and the media as currently established, on hold
// (ii)). Step 3 c): the <replaces-header-value> of its 200 (OK) goes to the transfer request ("transfer <held user>
// complete", clause 11.1.8.2.1), the roles of the two calls swapped. Step 3 d): without one, or with the re-INVITE
// refused, the failure is indicated and the rest skipped: the current call taken off hold, the announced transfer
// before it as it was.
void Client::announce_to_held() {
  if (status_.value("call_state", "") != "active" || call_type_ != "private" || !remote_)
    throw std::runtime_error("an announced transfer requires an active private call");
  auto media = call_reinvite_offer();
  media.direction = "sendonly";
  McpttInfo hold;
  hold.session_type = "private";
  sip_.reinvite(call_reinvite_dialog(), media, info_parts(hold), [this, dialog = dialog_](const SipResponse &response) {
    if (response.status_code < 200) return;
    if (response.status_code >= 300 || dialog != dialog_ || !held_) {
      failure("hold for announced transfer: " + std::to_string(response.status_code));
      return;
    }
    schedule([this, dialog] {
      if (dialog != dialog_ || !held_) return;
      const auto previous_replaces = announced_replaces_;
      auto current = suspend_call();
      resume_call(std::move(*held_));
      held_ = std::move(current);
      event("private_call_held", {{"dialog", dialog}, {"transferred", held_->private_peer}});
      status_["announced_transfer"] = {{"state", "announcing-reinvite"},
                                       {"target", private_peer_},
                                       {"transferred", held_->private_peer},
                                       {"existing", true}};
      auto offer = call_reinvite_offer();
      offer.direction = "sendonly";
      McpttInfo announce;
      announce.session_type = "private";
      announce.service = {{"transfer-announced-ind", "true"}};
      const auto announced = dialog_;
      const auto fail = [this, previous_replaces](const std::string &why) {
        failure("announced transfer by re-INVITE: " + why);
        swap_held_call(previous_replaces, "failed");
        event("announced_transfer_failed", {{"reason", why}});
      };
      try {
        sip_.reinvite(call_reinvite_dialog(), offer, info_parts(announce),
                      [this, announced, previous_replaces, fail](const SipResponse &answer) {
                        if (answer.status_code < 200) return;
                        schedule([this, announced, previous_replaces, fail, answer] {
                          if (announced != dialog_ || !held_) return; // a call gone meanwhile (call_media.cpp)
                          if (answer.status_code >= 300) {
                            fail(std::to_string(answer.status_code));
                            return;
                          }
                          std::string replaces;
                          for (const auto &part : answer.parts)
                            if (part.content_type == mcptt_mime)
                              if (const auto info = parse_mcptt_info(part.body);
                                  info.service.contains("replaces-header-value"))
                                replaces = info.service.at("replaces-header-value");
                          if (replaces.empty()) {
                            fail("no <replaces-header-value> in the 200 (OK)");
                            return;
                          }
                          announced_target_ = private_peer_;
                          announced_replaces_ = replaces;
                          announced_existing_ = previous_replaces;
                          status_["announced_transfer"] = {{"state", "announcing"},
                                                           {"target", announced_target_},
                                                           {"transferred", held_->private_peer},
                                                           {"replaces", true},
                                                           {"existing", true}};
                          event("announced_transfer_target_answered",
                                {{"target", announced_target_}, {"replaces", replaces}, {"existing", true}});
                        });
                      });
      } catch (const std::exception &error) {
        fail(error.what());
      }
    });
  });
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.8.2.3 step 3: the current call and the held one change places again (a failed or withdrawn
// announcement by re-INVITE): the current call stays on hold, the held one is taken off hold (RFC 5359 section 2.1)
// and is again the announcing call of the transfer before, whose target's dialog was replaces.
void Client::swap_held_call(std::string replaces, const std::string &state) {
  if (!held_) return;
  auto current = suspend_call();
  resume_call(std::move(*held_));
  held_ = std::move(current);
  announced_target_ = private_peer_;
  announced_replaces_ = std::move(replaces);
  announced_existing_.reset();
  status_["announced_transfer"] = {{"state", "announcing"},
                                   {"target", announced_target_},
                                   {"transferred", held_->private_peer},
                                   {"replaces", !announced_replaces_.empty()},
                                   {"reinvite", state}};
  local_.direction = "sendrecv";
  McpttInfo resume;
  resume.session_type = "private";
  sip_.reinvite(call_reinvite_dialog(), call_reinvite_offer(), info_parts(resume));
  event("private_call_resumed", {{"dialog", dialog_}});
}

//------------------------------------------------------------------------------
// TS 24.379 clauses 11.1.8.2.1 (on the response, steps 2 and 2 a)) and 11.1.8.2.3 steps 2 d) and 2 e): the current
// call of a transfer is ended as clause 11.1.3 has it: by BYE (clause 11.1.3.1.1.1), or over the pre-established
// session by REFER "BYE" (clauses 11.1.3.1.2.1 and 6.2.5.2), the call having no dialog of its own.
void Client::end_transfer_call() {
  if (!call_over_pre_session()) {
    sip_.bye(dialog_);
    return;
  }
  talking_ = requesting_ = live_talk_ = false;
  transmit_.clear();
  transmit_offset_ = 0;
  floor_timers_ = participant_timers();
  pre_session_leave();
}

//------------------------------------------------------------------------------
// The same for the held call of a transfer, no longer in held_.
void Client::end_held_call(const CallSnapshot &held) {
  if (held.dialog.starts_with("pre-call-"))
    pre_session_leave_held(held);
  else
    sip_.bye(held.dialog);
}

//------------------------------------------------------------------------------
// TS 24.379 clause 11.1.8.2.3: the announced transfer is cancelled: leave the call with the target and take the held
// call off hold (RFC 5359 section 2.1).
void Client::resume_held() {
  if (!held_) return;
  if (!dialog_.empty()) {
    const auto current = dialog_;
    end_transfer_call();
    call_state(current, SipCallState::disconnected, 200);
  }
  resume_call(std::move(*held_));
  held_.reset();
  announced_target_.clear();
  announced_replaces_.clear();
  announced_existing_.reset();
  status_["announced_transfer"]["state"] = "cancelled";
  local_.direction = "sendrecv";
  McpttInfo resume;
  resume.session_type = "private";
  sip_.reinvite(call_reinvite_dialog(), call_reinvite_offer(), info_parts(resume));
  event("private_call_resumed", {{"dialog", dialog_}});
}

//------------------------------------------------------------------------------
// Command: private call services, requesting side: call-back (TS 24.379 clause 11.1.5.2.1, fulfilment clause
// 11.1.5.2.3), remotely initiated group call (clause 10.1.5.2.1) and private call (clause 11.1.7.2.1), private call
// transfer (clause 11.1.8.2.1, announced clause 11.1.8.2.3) and forwarding (clause 11.1.9.2.1):
//   callback <id> [low|normal|high] | callback-cancel <id> | callback-fulfil <id>
//   remote-call <remote id> <target id> [auto|manual|force-auto] [silent] [priority=<namespace.value>]
//   remote-group-call <remote id> <group id> [silent] [priority=<namespace.value>]
//   transfer <target id> [announced|complete|cancel] | forward <target id> [fa]
void Client::private_service_command(const std::string &cmd) {
  // priority=<namespace.value>: the <ric-app-level-priority> of a remote request.
  std::string priority, kept, word;
  for (std::istringstream all(cmd); all >> word;)
    if (word.starts_with("priority="))
      priority = word.substr(9);
    else
      kept += word + " ";
  std::istringstream words(kept);
  std::string verb, first, second, third, fourth;
  words >> verb >> first >> second >> third >> fourth;
  if (first.empty() || !authorized_)
    throw std::runtime_error("private call service requires a target and authorization");
  if (!priority.empty() && verb != "remote-group-call" && verb != "remote-call")
    throw std::runtime_error("priority= applies to remotely initiated call requests");
  McpttInfo info;
  if (verb == "callback" || verb == "callback-cancel") {
    const bool cancel = verb == "callback-cancel";
    require_profile({cancel ? "allow-cancel-private-call-call-back" : "allow-request-private-call-call-back"});
    if (cancel && !pccb_requesting_.contains(first)) throw std::runtime_error("no call-back request to cancel");
    if (cancel)
      info.service = {{"request-type", "private-call-call-back-cancel-request"}};
    else {
      // TS 24.379 clause 11.1.5.2.1 a) iii): <time-of-request> in the form of clause F.1.3 19) f) i),
      // "YYYY-MM-DDThh:mm:ss", which has no time zone designator. The time is UTC; F.1.3 does not say which time
      // scale the form uses (openmcs-server docs/3GPP_CORRECTION_CANDIDATES.md P34).
      auto time_of_request = utc_timestamp();
      if (time_of_request.ends_with('Z')) time_of_request.pop_back();
      info.service = {{"request-type", "private-call-call-back-request"},
                      {"urgency-ind", second.empty() ? "normal" : second},
                      {"time-of-request", time_of_request}};
    }
    pccb_requesting_[first] = cancel ? "PCCB-I4: cancel-pending" : "PCCB-I2: confirm-pending";
    send_service_message(first, info, [this, first, cancel](const SipResponse &response) {
      if (response.status_code >= 300)
        pccb_requesting_.erase(first);
      else if (cancel && pccb_requesting_.value(first, "") != "PCCB-I4: cancel-pending")
        pccb_requesting_.erase(first);
    });
  } else if (verb == "callback-fulfil") {
    if (!pccb_target_.contains(first)) throw std::runtime_error("no call-back request from that user");
    private_call(first + " manual"); // TS 24.379 clause 11.1.5.2.3: manual commencement
  } else if (verb == "remote-group-call") {
    // TS 24.379 clause 10.1.5.2.1: ask a remote user to place a group call.
    require_profile({"allow-request-remote-init-group-call"});
    if (second.empty()) throw std::runtime_error("usage: remote-group-call <remote id> <group id> [silent]");
    // TS 24.379 clause 10.1.5.2.1 step 1A: no remotely initiated call on a preconfigured-use-only group. A
    // group document is served to members only; otherwise the server decides (167).
    auto document = http_.request("GET",
                                  groups_xcap() + "/global/byGroupID/" + xcap_segment(second),
                                  {}, {{"Authorization", bearer()}});
    if (document.status == 200 && group_preconfigured_use_only(document.body))
      throw std::runtime_error("calls are not allowed on the preconfigured group");
    info.request_uri = second; // targeted group
    info.service = {{"request-type", "remotely-initiated-group-call-request"},
                    {"notify-remote-user", third == "silent" ? "false" : "true"}};
    if (!priority.empty()) info.service["ric-app-level-priority"] = priority;
    send_service_message(first, info);
  } else if (verb == "remote-call") {
    require_profile({"allow-request-remote-init-private-call"});
    if (second.empty()) throw std::runtime_error("usage: remote-call <remote id> <target id> [mode] [silent]");
    info.called_party = second;
    info.service = {{"request-type", "remotely-initiated-private-call-request"},
                    {"notify-remote-user", third == "silent" || fourth == "silent" ? "false" : "true"}};
    if (third == "auto" || third == "manual" || third == "force-auto")
      info.service["ric-commencement-mode"] = third == "force-auto" ? "force-auto-mode" : third + "-mode";
    if (!priority.empty()) info.service["ric-app-level-priority"] = priority;
    send_service_message(first, info);
  } else if (verb == "transfer" && (second == "announced" || second == "complete" || second == "cancel")) {
    announced_transfer(first, second);
  } else if (verb == "transfer") {
    require_profile({"allow-call-transfer"});
    if (call_type_ != "private" || private_peer_.empty() || status_.value("call_state", "") != "active")
      throw std::runtime_error("transfer requires an active private call");
    info.called_party = first;
    info.service = {{"request-type", "transfer-private-call-request"}};
    info.call_to_functional_alias = false;
    send_service_message(private_peer_, info);
  } else if (verb == "forward") {
    // TS 24.379 clause 11.1.9.2.1 step 1: <allow-call-fwd-manual-any> of the user profile.
    require_profile({"allow-call-fwd-manual-any"});
    // NOTE 1: forward a ringing incoming private call (manual commencement mode), then decline it with 175.
    if (call_type_ != "private" || !pending_answer_ || private_peer_.empty())
      throw std::runtime_error("forward requires a ringing incoming private call");
    // TS 24.379 clause 11.1.1.2.1.2 8) b): the invited client "shall not forward the first-to-answer call".
    if (first_to_answer_) throw std::runtime_error("a first-to-answer call is not forwarded");
    // Step 1A: "if the incoming SIP INVITE request contains a <forwarding-other-list> element with one or more
    // <entry> elements should indicate to the requesting MCPTT user that the maximum number of allowed forwardings is
    // exceeded and shall skip the rest of the steps".
    if (!incoming_forwarding_others_.empty()) {
      status_["last_forwarding_request"] = {{"target", first}, {"state", "refused"},
                                            {"reason", "maximum number of forwardings exceeded"}};
      event("private_call_forwarding_refused",
            {{"target", first}, {"forwardings", incoming_forwarding_others_.size()}});
      return;
    }
    // Step 2) d) i): B) <call-to-functional-alias-ind> "true" for a target functional alias ("forward <alias> fa"),
    // D) <forwarded-by-functional-alias> the INVITE's <called-functional-alias-URI>, E) <forwarded-by-mcptt-id> the
    // MCPTT ID of the INVITE's <mcptt-request-uri>, F) <forwarding-target-orig-id> the target.
    info.call_to_functional_alias = second == "fa";
    info.service = {{"request-type", "forward-private-call-request"},
                    {"forwarding-reason", "manual-input"},
                    {"forwarded-by-mcptt-id", incoming_request_uri_.empty() ? user() : incoming_request_uri_},
                    {"forwarding-target-orig-id", first}};
    if (const auto alias = status_.value("called_functional_alias", std::string{}); !alias.empty())
      info.service["forwarded-by-functional-alias"] = alias;
    status_["last_forwarding_request"] = {{"target", first}, {"state", "requested"}};
    send_service_message(private_peer_, info, [this](const SipResponse &response) {
      // "Upon receipt of a SIP 4xx, 5xx or 6xx response [...] should indicate to the requesting MCPTT user the
      // failure of the sent private call forwarding request".
      if (response.status_code >= 400) {
        status_["last_forwarding_request"]["state"] = "failed";
        status_["last_forwarding_request"]["status"] = response.status_code;
        event("private_call_forwarding_failed", {{"status", response.status_code}});
      }
      if (response.status_code >= 300 || !pending_answer_ || dialog_.empty()) return;
      SipResponse declined;
      declined.status_code = 480;
      declined.headers = {{"Warning", "399 mcx \"175 call is forwarded\""}};
      pending_answer_.reset();
      sip_.answer(dialog_, declined);
    });
  } else
    throw std::runtime_error("unknown private call service command");
  event("private_service_command", {{"verb", verb}, {"target", first}});
}

} // namespace mcx
