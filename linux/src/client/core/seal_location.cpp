//
// OpenMCS Licence Information : AGPL-3.0-or-later
//

// SEAL location management client: location reporting configuration, the reports its triggers cause, on-demand
// reports, the cancellation of the triggers, requests for another user's location and history reports
// (TS 24.545 clauses 6.2.2 to 6.2.5 and 6.2.20). Member functions of Client (declared in client.hpp).
//
// Specifications: TS 24.545 V19.4.0 (Rel-19).
#include "client.hpp"

namespace mcx {

//------------------------------------------------------------------------------
// Helper: publish the SEAL location client's state in status_["seal"].
void Client::seal_status() {
  status_["seal"] = {{"started", seal_.started},
                     {"offline", seal_.offline},
                     {"cancelled", seal_.cancelled},
                     {"periodic", seal_.config.periodic},
                     {"triggers", seal_.config.reporting.triggers.size()},
                     {"reports_sent", seal_.sent},
                     {"reports_by_trigger", seal_.by_trigger},
                     {"last_triggers", seal_.last_triggers},
                     {"requests_answered", seal_.answered},
                     {"requested", seal_.requested},
                     {"stored", seal_.stored.size()},
                     {"stored_total", seal_.stored_total},
                     {"history_sent", seal_.history_sent},
                     {"last_status", seal_.last_status},
                     {"report_uri", seal_.config.report_uri},
                     {"request_uri", seal_.config.request_uri}};
}

//------------------------------------------------------------------------------
// TS 24.545 clause 6.2.2.2.1: the location management client reads its location reporting configuration from the
// location management server (HTTP GET), stores it, sets the location reporting triggers accordingly and starts the
// minimum-report-interval timer. It then polls the server for the requests of clauses 6.2.3.2 and 6.2.5.2.
void Client::seal_start() {
  const auto &endpoints = cfg_.at("endpoints");
  if (!endpoints.contains("lms")) throw std::runtime_error("no location management server is configured");
  const auto url =
      endpoints.at("lms").get<std::string>() + "/seal-lm/v1/users/" + url_encode(user()) + "/configuration";
  const auto response =
      http_.request("GET", url, {}, {{"Authorization", bearer()}, {"Accept", seal::location_mime}});
  seal_.last_status = response.status;
  if (response.status != 200)
    throw std::runtime_error("SEAL location configuration: " + std::to_string(response.status));
  seal_.config = seal::parse_configuration(response.body);
  if (seal_.config.report_uri.empty() || seal_.config.reporting.triggers.empty())
    throw std::runtime_error("SEAL configuration without a report URI or a trigger");
  seal_.started = true;
  seal_.cancelled = false;
  seal_reporter_.configure(seal_.config.reporting, monotonic_ms());
  seal_open_channel();
  event("seal_configuration_received", {{"periodic", seal_.config.periodic},
                                        {"minimum_interval", seal_.config.minimum_interval},
                                        {"triggers", seal_.config.reporting.triggers.size()}});
  seal_status();
}

//------------------------------------------------------------------------------
// Helper: the client has no HTTP listener: the HTTP POST requests of TS 24.545 clauses 6.2.3.2 (<request>) and
// 6.2.5.2 (an empty <configuration>) reach it as the answers of a long poll at the request URI of its configuration,
// read by a thread of its own; seal_tick handles what it received.
void Client::seal_open_channel() {
  seal_close_channel();
  if (seal_.config.request_uri.empty()) return;
  seal_.channel = std::make_shared<SealChannel>();
  seal_.channel->authorization = bearer();
  seal_.channel->offline = seal_.offline;
  std::thread([channel = seal_.channel, client = http_, url = seal_.config.request_uri + "?wait=8"] {
    while (channel->running) {
      bool polled = false;
      if (!channel->offline) {
        std::string authorization;
        {
          std::lock_guard lock(channel->mutex);
          authorization = channel->authorization;
        }
        try {
          const auto response = client.request("POST", url, {}, {{"Authorization", authorization}});
          if (response.status == 200) {
            polled = true;
            std::lock_guard lock(channel->mutex);
            for (const auto &request : response.json().value("requests", Json::array()))
              channel->received.push_back(request.get<std::string>());
          }
        } catch (const std::exception &) {
          // The next poll tries again.
        }
      }
      if (!polled) std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
  }).detach();
}

//------------------------------------------------------------------------------
// Helper: the polling thread ends after its current long poll (it holds the channel until then).
void Client::seal_close_channel() {
  if (!seal_.channel) return;
  seal_.channel->running = false;
  seal_.channel.reset();
}

//------------------------------------------------------------------------------
// TS 24.545 clause 6.2.2.2.2: send a location report to the report URI of the configuration: the <trigger-id> of
// each trigger met, the location elements requested and the timestamp; answering a request, its request-id as
// report-id (clause 6.2.3.1 c)). While offline a report its triggers caused is stored for the history report of
// clause 6.2.20.2.
void Client::seal_send(const location::Report &report) {
  if (!report.location.coordinate) return; // nothing measured yet
  seal::Fix fix{report.location.coordinate->latitude, report.location.coordinate->longitude, utc_timestamp(), false,
                report.location.serving_ncgi.value_or(std::string{})};
  if (seal_.offline) {
    if (!report.id.empty()) return;
    seal_.stored.push_back(fix);
    ++seal_.stored_total;
    return;
  }
  try {
    const auto response =
        http_.request("POST", seal_.config.report_uri, seal::report_xml(user(), report.triggers, fix, report.id),
                      {{"Authorization", bearer()}, {"Content-Type", seal::location_mime}});
    seal_.last_status = response.status;
    if (response.status == 200) {
      ++seal_.sent;
      seal_.last_triggers = report.triggers;
      for (const auto &id : report.triggers) seal_.by_trigger[id] = seal_.by_trigger.value(id, 0u) + 1;
      if (!report.id.empty()) ++seal_.answered;
    } else
      event("seal_report_refused", {{"status", response.status}});
  } catch (const std::exception &error) {
    seal_.last_status = 0;
    event("seal_report_failed", {{"reason", error.what()}});
  }
}

//------------------------------------------------------------------------------
// TS 24.545 clauses 6.2.3.1 and 6.2.5.1: what the location management server sent on the channel. A <request> for
// this user is answered with a location report naming it; a <configuration> without child elements deletes the
// stored configuration and stops the location reporting (on-demand requests are still answered).
void Client::seal_demand(const std::string &document, std::uint64_t now) {
  seal::Demand demand;
  try {
    demand = seal::parse_demand(document);
  } catch (const std::exception &error) {
    event("seal_request_rejected", {{"reason", error.what()}});
    return;
  }
  if (!demand.user.empty() && demand.user != user()) {
    event("seal_request_rejected", {{"reason", "for another user"}, {"user", demand.user}});
    return;
  }
  if (demand.kind == seal::Demand::Kind::Cancel) {
    seal_.config.reporting = {};
    seal_.config.periodic = seal_.config.minimum_interval = 0;
    seal_.cancelled = true;
    seal_reporter_.configure(seal_.config.reporting, now);
    event("seal_triggers_cancelled", Json::object());
    return;
  }
  event("seal_request_received", {{"request_id", demand.request_id}});
  seal_send(seal_reporter_.answer(demand.request_id, now));
}

//------------------------------------------------------------------------------
// TS 24.545 clause 6.2.2.1: handle the requests the channel received, and send a location report when at least one
// trigger criterion is met and the minimum-report-interval timer is not running.
void Client::seal_tick(std::uint64_t now) {
  if (!seal_.started) return;
  bool changed = false;
  if (seal_.channel) {
    std::deque<std::string> received;
    {
      std::lock_guard lock(seal_.channel->mutex);
      received.swap(seal_.channel->received);
      seal_.channel->authorization = bearer();
    }
    for (const auto &document : received) seal_demand(document, now);
    changed = !received.empty();
  }
  if (const auto report = seal_reporter_.poll(now)) {
    seal_send(*report);
    changed = true;
  }
  if (changed) seal_status();
}

//------------------------------------------------------------------------------
// TS 24.545 clause 6.2.4.1: the user asks for the location of another user: an HTTP POST to the report URI with the
// <requested-identity> and a <report-request> asking for an immediate report; the answer carries the position.
// seal request <MCPTT ID>
void Client::seal_request(const std::string &target) {
  if (seal_.config.report_uri.empty()) throw std::runtime_error("no SEAL location reporting configuration");
  const auto response =
      http_.request("POST", seal_.config.report_uri, seal::report_request_xml(user(), target),
                    {{"Authorization", bearer()}, {"Content-Type", seal::location_mime}, {"Accept", seal::location_mime}});
  Json entry = {{"status", response.status}};
  if (response.status == 200) {
    const auto answer = seal::parse_answer(response.body);
    entry["reports"] = answer.reports.size();
    for (const auto &report : answer.reports) {
      if (report.user != target) continue;
      entry["latitude"] = location::decode_latitude(report.fix.latitude);
      entry["longitude"] = location::decode_longitude(report.fix.longitude);
      entry["timestamp"] = report.fix.timestamp;
      if (!report.fix.ncgi.empty()) entry["ncgi"] = report.fix.ncgi;
    }
  }
  seal_.requested[target] = entry;
  event("seal_request_answer", {{"user", target}, {"status", response.status}});
  seal_status();
}

//------------------------------------------------------------------------------
// TS 24.545 clause 6.2.20.2: back online, send the positions stored while offline in a history location result
// report to the location management server.
void Client::seal_online() {
  seal_.offline = false;
  if (seal_.channel) seal_.channel->offline = false;
  if (!seal_.stored.empty() && !seal_.config.history_uri.empty()) {
    const auto response = http_.request("POST", seal_.config.history_uri, seal::history_xml("history", seal_.stored),
                                        {{"Authorization", bearer()}, {"Content-Type", seal::location_mime}});
    seal_.last_status = response.status;
    if (response.status != 200)
      throw std::runtime_error("SEAL history location result report: " + std::to_string(response.status));
    seal_.history_sent += static_cast<unsigned>(seal_.stored.size());
    event("seal_history_sent", {{"reports", seal_.stored.size()}});
    seal_.stored.clear();
  }
  seal_status();
}

//------------------------------------------------------------------------------
// Helper: the command "seal start | request <MCPTT ID> | offline | online | stop"; offline is a test aid standing in
// for a loss of connectivity.
void Client::seal_command(const std::string &cmd) {
  const auto verb = cmd.substr(5);
  if (verb == "start")
    seal_start();
  else if (verb.starts_with("request ") && verb.size() > 8)
    seal_request(verb.substr(8));
  else if (verb == "offline") {
    seal_.offline = true;
    if (seal_.channel) seal_.channel->offline = true;
    seal_status();
  } else if (verb == "online")
    seal_online();
  else if (verb == "stop") {
    seal_.started = false;
    seal_close_channel();
    seal_reporter_.configure(location::Configuration{}, monotonic_ms());
    seal_status();
  } else
    throw std::runtime_error("seal start|request <MCPTT ID>|offline|online|stop");
}

} // namespace mcx
