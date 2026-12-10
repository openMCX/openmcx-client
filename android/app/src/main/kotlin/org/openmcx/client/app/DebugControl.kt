//
// OpenMCX Licence Information : AGPL-3.0-or-later
//

package org.openmcx.client.app

import android.content.Context
import android.net.LocalServerSocket
import android.net.LocalSocket
import android.util.Log
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.withTimeoutOrNull
import org.json.JSONArray
import org.openmcx.client.app.attachments.AttachmentFiles
import org.openmcx.client.mcdata.DispositionRequest
import org.openmcx.client.mcdata.FdPolicy
import org.openmcx.client.mcdata.FdRecord
import org.openmcx.client.mcdata.FdService
import org.openmcx.client.mcptt.Call
import org.openmcx.client.mcptt.Commencement
import org.openmcx.client.mcptt.FloorState
import org.openmcx.client.mcptt.McpttService
import org.openmcx.client.mcvideo.McvideoService
import org.openmcx.client.mcvideo.TxState
import org.openmcx.client.mcvideo.VideoCall
import org.openmcx.client.sip.Framed
import org.openmcx.client.sip.NameAddr
import org.openmcx.client.sip.SocketConnector
import org.openmcx.client.sip.StreamFramer
import org.openmcx.client.sip.UaIdentity
import org.openmcx.client.sip.UserAgent
import org.json.JSONObject
import java.net.InetAddress

/**
 * Debug-build control endpoint for the lab tests: a local abstract socket taking one JSON
 * request per line, reachable from the host with `adb forward tcp:N localabstract:mcxclient-control`.
 *
 * Request:  {"cmd": "status", "args": []}
 * Response: {"ok": true, "result": ...} or {"ok": false, "error": "..."}
 */
class DebugControl(private val context: Context) {

    suspend fun serve() = withContext(Dispatchers.IO) {
        val server = LocalServerSocket(SOCKET)
        Log.i(TAG, "control listening on @$SOCKET")
        server.use {
            while (true) {
                val socket = server.accept()
                launch { handle(socket) }
            }
        }
    }

    private suspend fun handle(socket: LocalSocket) = socket.use {
        val reader = socket.inputStream.bufferedReader()
        val writer = socket.outputStream.bufferedWriter()
        while (true) {
            val line = reader.readLine() ?: break
            val response = try {
                val request = JSONObject(line)
                val args = request.optJSONArray("args") ?: JSONArray()
                JSONObject().put("ok", true).put("result", execute(request.getString("cmd"), List(args.length()) { args.getString(it) }))
            } catch (e: Exception) {
                JSONObject().put("ok", false).put("error", e.message ?: e.toString())
            }
            writer.write(response.toString())
            writer.newLine()
            writer.flush()
        }
    }

    private suspend fun execute(cmd: String, args: List<String>): Any = when (cmd) {
        "ping" -> "pong"
        "sip-probe" -> sipProbe()
        "resolve" -> JSONArray(InetAddress.getAllByName(args.single()).map { it.hostAddress })
        "status" -> status()
        // log-off, log-on: the user's log-off of every MC service (TS 24.379 §7.2.1A step 4), and back.
        "log-off" -> { Engine.client!!.logOff(); status() }
        "log-on" -> { Engine.client!!.logOn(); "logging on" }
        "retry" -> { Engine.client!!.retryNow(); "retrying" }
        "sign-in" -> { Engine.client!!.signIn(); "signing in" }
        // The process ends as on a crash (SIGKILL, as kill -9) just after the reply, so that the tests can check that
        // Android restarts the sticky service without root on the phone.
        "die" -> "dying".also { Thread { Thread.sleep(300); android.os.Process.killProcess(android.os.Process.myPid()) }.start() }
        // private <target> [auto|manual|force] [no-floor] [emergency [alert]] [implicit|explicit] [granted] [<wav>]
        "private" -> call { it.privateCall(args[0], when (args.getOrNull(1) ?: "auto") {
            "manual" -> Commencement.MANUAL; "force" -> Commencement.FORCED; else -> Commencement.AUTOMATIC }, floorControl = "no-floor" !in args,
            emergency = "emergency" in args, implicit = implicitChoice(args), alert = "alert" in args) }
        // Functional aliases (TS 24.379 §9A), as the reference client: fa activate|takeover|deactivate <alias>..., fa use <alias>|none
        "fa" -> functionalAlias(args, org.openmcx.client.body.McService.MCPTT)
        // The same for MCData (TS 24.282 §22) and MCVideo (TS 24.281 §20), as the reference client's mcdata-fa and mcvideo-fa.
        "mcdata-fa" -> functionalAlias(args, org.openmcx.client.body.McService.MCDATA)
        // mcvideo-fa bind|unbind <alias> <group>[,<group>...] (TS 24.281 §20.4.2.1, the Linux client's mcvideo-fa-bind)
        "mcvideo-fa" -> if (args.firstOrNull() in setOf("bind", "unbind")) {
            require(args.size == 3) { "usage: mcvideo-fa bind|unbind <alias> <group>[,<group>...]" }
            resultJson(mcvideo().bindAlias(args[0] == "bind", args[1], args[2].split(',').filter { it.isNotEmpty() }))
        } else functionalAlias(args, org.openmcx.client.body.McService.MCVIDEO)
        // sds-fa <alias> <text> [--disposition ...]: a one-to-one SDS to a functional alias (TS 24.282 §9.2.2.2.1 step 2b ii A)
        "sds-fa" -> sds(args, group = false, toAlias = true)
        // video-call-fa <alias> [manual] [notc]: a private video call to a functional alias (TS 24.281 §10.2.2.2.1, §20)
        "video-call-fa" -> videoJson(mcvideo().privateCallToAlias(args[0],
            if ("manual" in args) Commencement.MANUAL else Commencement.AUTOMATIC, transmissionControl = "notc" !in args))
        // private-fa <alias> [auto|manual|force] [no-floor]: a private call to a functional alias (§11.1.1.2.1.1 step 14c)
        "private-fa" -> call { it.privateCallToAlias(args[0], when (args.getOrNull(1) ?: "auto") {
            "manual" -> Commencement.MANUAL; "force" -> Commencement.FORCED; else -> Commencement.AUTOMATIC }, floorControl = "no-floor" !in args) }
        "mute" -> { mcptt().setMuted(args.firstOrNull() != "off"); "ok" }
        // group [<group>] [emergency|imminent] [implicit|explicit] [granted] [<wav>]
        "group" -> call { it.groupCall(args.firstOrNull { a -> a.startsWith("sip:") } ?: Engine.client!!.config.mcptt!!.groups.first(),
            when { "emergency" in args -> "emergency"; "imminent" in args -> "imminent"; else -> "normal" }, implicitChoice(args)) }
        // priority emergency|imminent on|off: the state of the call in progress (§6.2.8)
        // priority emergency|imminent [off]   or   priority emergency off alert: cancel the user's own alert with it
        // (TS 24.379 §6.2.8.1.3 third case, group calls)
        "priority" -> { mcptt().setPriority(args[0] == "emergency", args.getOrNull(1) != "off", withAlert = args.getOrNull(2) == "alert")
            mcptt().active?.priority ?: "no call" }
        // emergency-state-cancel [<group>] [alert]: the in-progress emergency state of a group with no call ongoing,
        // cancelled by MESSAGE (TS 24.379 §12.1.1.5), with the user's own alert on it ("alert", 6))
        "emergency-state-cancel" -> {
            val handler = Engine.alertHandlers.firstOrNull { it.service == org.openmcx.client.location.LocationService.MCPTT }
                ?: throw IllegalStateException("MCPTT not started")
            val group = args.firstOrNull { it.startsWith("sip:") } ?: Engine.selectedGroup.value ?: throw IllegalArgumentException("no group")
            handler.cancelGroupEmergency(group, withAlert = "alert" in args)
            Engine.alertsChanged()
            "sent"
        }
        // imminent-state-cancel [<group>]: the in-progress imminent peril state of a group with no call ongoing, cancelled
        // by MESSAGE (TS 24.379 §10.1.6.2.1, "MIG 3" until the answer); a call ongoing on the group is cancelled in it
        // (§10.1.1.2.1.5, as "priority imminent off")
        "imminent-state-cancel" -> {
            val handler = Engine.alertHandlers.firstOrNull { it.service == org.openmcx.client.location.LocationService.MCPTT }
                ?: throw IllegalStateException("MCPTT not started")
            val group = args.firstOrNull { it.startsWith("sip:") } ?: Engine.selectedGroup.value ?: throw IllegalArgumentException("no group")
            val call = mcptt().active?.takeIf { it.groupId == group && it.state == "established" }
            if (call != null) mcptt().setPriority(emergency = false, enabled = false, call = call) else handler.cancelGroupImminent(group)
            Engine.alertsChanged()
            JSONObject().put("in_call", call != null).put("mig", handler.groupStore.of(group).mig.text)
        }
        // adhoc [broadcast] [emergency|imminent] <MCPTT ID>... | adhoc [broadcast] [emergency|imminent] criteria <criteria>
        // (TS 24.379 §17.2.2.1.1 steps 9, 11, 12; §6.2.8.1.21, §6.2.8.1.25; over the pre-established session §17.2.2.2.1)
        // | adhoc [emergency|imminent] alert-group [<ad hoc group>]: the call following an ad hoc group emergency alert
        // (§17.2.2.1.1 step 10 NOTE 1), by default this user's own MCPTT ad hoc alert's group, else a received one's
        "adhoc" -> call {
            val broadcast = args.firstOrNull() == "broadcast"
            var rest = if (broadcast) args.drop(1) else args
            val priority = rest.firstOrNull()?.takeIf { p -> p == "emergency" || p == "imminent" } ?: "normal"
            if (priority != "normal") rest = rest.drop(1)
            when (rest.firstOrNull()) {
                "criteria" -> it.adhocCall(emptyList(), rest.drop(1).joinToString(" "), broadcast, priority)
                "alert-group" -> it.adhocCall(emptyList(), priority = priority, alertGroup = rest.getOrNull(1) ?: adhocAlertGroup())
                else -> it.adhocCall(rest, broadcast = broadcast, priority = priority)
            }
        }
        // conference-subscribe [fetch] | conference-unsubscribe: the conference event package of the current group call
        // (TS 24.379 §10.1.3.2; made at once with mcptt.conference_auto_subscribe, the default)
        "conference-subscribe" -> JSONObject().put("status", mcptt().subscribeConference(fetch = args.firstOrNull() == "fetch"))
        "conference-unsubscribe" -> JSONObject().put("status", mcptt().unsubscribeConference())
        // adhoc-modify add <MCPTT ID>... [remove <MCPTT ID>...] | adhoc-modify remove ... | adhoc-modify criteria <criteria> (§17.2.6.1.1)
        "adhoc-modify" -> {
            if (args.firstOrNull() == "criteria") JSONObject().put("result", mcptt().modifyAdhoc(criteria = args.drop(1).joinToString(" ")))
            else {
                val add = mutableListOf<String>(); val remove = mutableListOf<String>(); var into: MutableList<String>? = null
                for (a in args) when (a) { "add" -> into = add; "remove" -> into = remove
                    else -> (into ?: throw IllegalArgumentException("usage: adhoc-modify add|remove <MCPTT ID>... | criteria <criteria>")) += a }
                JSONObject().put("result", mcptt().modifyAdhoc(add, remove))
            }
        }
        // adhoc-leave: leave the ad hoc call without releasing it (§17.2.4.1.1); adhoc-release: release it for all (§17.2.3.1.1)
        "adhoc-leave" -> { mcptt().hangup(releaseAll = false); lastChat = null; "left" }
        "adhoc-release" -> { mcptt().hangup(releaseAll = true); "released" }
        // rejoin [chat|adhoc]: the last chat group joined (§10.1.2.2.1.1) or the ad hoc call left (§17.2.5.1.1), by
        // default the one left last
        "rejoin" -> call { s -> when (args.firstOrNull()) {
            "adhoc" -> s.rejoinAdhoc()
            "chat" -> s.chatCall(lastChat ?: throw IllegalStateException("no chat group joined"))
            else -> lastChat?.let { s.chatCall(it) } ?: s.rejoinAdhoc()
        } }
        // chat [<group>] [emergency|imminent] [implicit|explicit]: initiate or join a chat group call (§10.1.2.2.1.1); leave with hangup
        "chat" -> call {
            val group = args.firstOrNull { a -> a.startsWith("sip:") } ?: Engine.client!!.config.mcptt!!.groups.first()
            lastChat = group
            it.chatCall(group, when { "emergency" in args -> "emergency"; "imminent" in args -> "imminent"; else -> "normal" }, implicitChoice(args))
        }
        // broadcast [<group>] [emergency|imminent]: a broadcast group call (§10.1.1.2.1.1, §6.2.8.2)
        "broadcast" -> call { it.broadcastCall(args.firstOrNull { a -> a.startsWith("sip:") } ?: Engine.client!!.config.mcptt!!.groups.first(),
            when { "emergency" in args -> "emergency"; "imminent" in args -> "imminent"; else -> "normal" }) }
        // first-to-answer <MCPTT ID> <MCPTT ID>... [emergency] [no-floor] [implicit|explicit] (§11.1.1.2.1.1 steps 10, 15)
        "first-to-answer" -> call { it.firstToAnswerCall(args.filter { a -> a.startsWith("sip:") }, emergency = "emergency" in args,
            floorControl = "no-floor" !in args, implicit = implicitChoice(args)) }
        // floor-priority <0..255>|none: the floor priority offered in group calls (TS 24.380 §14.3.3)
        "floor-priority" -> { mcptt().floorPriority = args.single().takeIf { it != "none" }?.toInt()?.also { require(it in 0..255) { "0..255" } }
            JSONObject().put("floor_priority", mcptt().floorPriority ?: JSONObject.NULL) }
        // regroup create <tgi> <preconfigured> <group>,<group>... | regroup users <tgi> <preconfigured> <MCPTT ID>,... | regroup remove <tgi>
        "regroup" -> resultJson(when (args.firstOrNull()) {
            "create" -> mcptt().regroups.request("create", args[1], args[2], groups = args[3].split(',').filter { it.isNotBlank() })
            "users" -> mcptt().regroups.request("create", args[1], args[2], users = args[3].split(',').filter { it.isNotBlank() })
            "remove" -> mcptt().regroups.request("remove", args[1])
            else -> throw IllegalArgumentException("usage: regroup create|users <tgi> <preconfigured> <list> | regroup remove <tgi>")
        })
        "regroups" -> regroupsJson()
        // temporary-create <document> <temporary group ID> <group>,<group>... [chat] [protected] (TS 24.481 §6.3.14.2)
        "temporary-create" -> resultJson(mcptt().regroups.temporaryCreate(args[0], args[1], args[2].split(',').filter { it.isNotBlank() },
            chat = "chat" in args.drop(3), protect = "protected" in args.drop(3)))
        // temporary-delete <document> (TS 24.481 §6.3.15.2)
        "temporary-delete" -> resultJson(mcptt().regroups.temporaryDelete(args.single()))
        // group-document <group>: read the group's document again and show what the client uses of it
        "group-document" -> Engine.client!!.refreshGroupDocument(args.single())?.let { d ->
            JSONObject().put("uri", d.uri).put("type", d.type).put("members", JSONArray(d.members))
                .put("preconfigured_use_only", d.preconfiguredUseOnly).put("user_priorities", JSONObject(d.userPriorities))
                .put("temporary_constituents", JSONArray(d.temporaryConstituents)).put("regrouped_into", JSONArray(d.regroupedInto))
        } ?: JSONObject.NULL
        // Ambient listening (TS 24.379 §11.1.6.2.1.1): ambient remote <MCPTT ID> listens to that user (remote-init);
        // ambient local <MCPTT ID> lets that user listen (local-init). ambient-source <wav>|none: what this phone's
        // microphone gives next when it is listened to (the lab's devices have none).
        "ambient" -> {
            require(args.size == 2 && args[0] in setOf("remote", "local")) { "usage: ambient remote|local <MCPTT ID>" }
            call { it.ambientCall(args[1], local = args[0] == "local") }
        }
        "ambient-source" -> {
            Engine.fileAudio?.nextSource = args.single().takeIf { it != "none" }?.let { java.io.File(it).also { f -> require(f.canRead()) { "cannot read $it" } } }
            "ok"
        }
        // Private call services, as the reference client (TS 24.379 §11.1.5, §11.1.7, §10.1.5, §11.1.8, §11.1.9):
        //   callback <MCPTT ID> [low|normal|high] | callback-cancel <MCPTT ID> | callback-fulfil <MCPTT ID>
        //   remote-call <remote ID> <target ID> [auto|manual|force-auto] [silent] [priority=<namespace.value>]
        //   remote-group-call <remote ID> <group> [silent] [priority=<namespace.value>]
        //   transfer <MCPTT ID> [fa] | forward <MCPTT ID> [fa] | call-services
        //   remote-select <MCPTT ID> <group> (the remote change of a selected group, §10.1.4.2.1)
        //   transfer <MCPTT ID> announced|complete|cancel (the announced transfer, §11.1.8.2.3; to a user this client is
        //   already in a call with, step 3), by re-INVITE)
        "callback" -> resultJson(mcptt().services.requestCallBack(args[0], args.getOrNull(1) ?: "normal"))
        "callback-cancel" -> resultJson(mcptt().services.cancelCallBack(args.single()))
        "callback-fulfil" -> callJson(mcptt().services.fulfilCallBack(args.single()))
        "remote-call" -> {
            require(args.size >= 2) { "usage: remote-call <remote ID> <target ID> [auto|manual|force-auto] [silent] [priority=<namespace.value>]" }
            val mode = when { "force-auto" in args -> Commencement.FORCED; "manual" in args -> Commencement.MANUAL; "auto" in args -> Commencement.AUTOMATIC
                else -> null }
            resultJson(mcptt().services.remotePrivateCall(args[0], args[1], mode, notify = "silent" !in args,
                priority = args.firstOrNull { it.startsWith("priority=") }?.removePrefix("priority=")))
        }
        "remote-group-call" -> {
            require(args.size >= 2) { "usage: remote-group-call <remote ID> <group> [silent] [priority=<namespace.value>]" }
            resultJson(mcptt().services.remoteGroupCall(args[0], args[1], notify = "silent" !in args,
                priority = args.firstOrNull { it.startsWith("priority=") }?.removePrefix("priority=")))
        }
        "remote-select" -> {
            require(args.size == 2) { "usage: remote-select <MCPTT ID> <group>" }
            resultJson(mcptt().services.changeSelectedGroup(args[0], args[1]))
        }
        "transfer" -> when (args.getOrNull(1)) {
            "announced" -> callJson(mcptt().services.announceTransfer(args[0]))
            "complete" -> resultJson(mcptt().services.completeTransfer())
            "cancel" -> { mcptt().services.cancelTransfer(); "cancelled" }
            else -> resultJson(mcptt().services.transfer(args[0], toAlias = args.getOrNull(1) == "fa"))
        }
        "forward" -> resultJson(mcptt().services.forward(args[0], toAlias = args.getOrNull(1) == "fa"))
        "call-services" -> callServicesJson()
        "answer" -> mcptt().answer()
        "reject" -> mcptt().reject()
        "hangup" -> { mcptt().hangup(); "released" }
        // floor [release|queue|preempt] [wav]: press or release PTT; `queue` requests without holding PTT, so a queued grant waits
        // for floor-confirm (TS 24.380 §6.2.4.9.12) and lapses after T132 without it (§6.2.4.9.13); `preempt`
        // requests with pre-emptive floor priority (§6.2.4.4.11 7.). A WAV file (a path on
        // the device) is what the burst sends, as for ptt.
        "floor" -> {
            args.firstOrNull { it.endsWith(".wav") }?.let { Engine.fileAudio?.nextSource = java.io.File(it) }
            // A request that sends no Floor Request (the floor already granted, a request pending or queued) is
            // an action not performed: false.
            val sent = when (args.firstOrNull()) { "release" -> { mcptt().pttRelease(); true }; "queue" -> mcptt().pttPress(hold = false)
                "preempt" -> mcptt().pttPress(preempt = true)
                else -> mcptt().pttPress() }
            if (sent) "ok" else false
        }
        "floor-confirm" -> if (mcptt().confirmFloor()) "ok" else throw IllegalStateException("no queued floor grant awaiting confirmation")
        "queue-status" -> if (mcptt().requestQueuePosition()) "ok" else throw IllegalStateException("no queued floor request")
        "ptt" -> ptt(args[0], args.getOrNull(1)?.toDouble() ?: 5.0)
        // answer-mode automatic|manual: the local answer mode, then the settings-only PUBLISH (TS 24.379 §7.2.3).
        "answer-mode" -> {
            require(args.firstOrNull() in setOf("automatic", "manual")) { "usage: answer-mode automatic|manual" }
            mcptt().answerMode = args[0]
            val published = if (Engine.client?.status?.value?.mcptt?.authorised == true) procedures().settingsPublish() else null
            JSONObject().put("answer_mode", args[0]).put("settings_publication", published?.let(::resultJson) ?: JSONObject.NULL)
        }
        // Service settings (TS 24.379 §7.2.3, §7.2.4), as the reference client: settings-publish [remove],
        // settings-subscribe [fetch], settings-resubscribe, settings-unsubscribe.
        "settings-publish" -> {
            require(args.isEmpty() || args == listOf("remove")) { "usage: settings-publish [remove]" }
            resultJson(procedures().settingsPublish(remove = args.firstOrNull() == "remove"))
        }
        "settings-subscribe" -> {
            require(args.isEmpty() || args == listOf("fetch")) { "usage: settings-subscribe [fetch]" }
            resultJson(procedures().settingsSubscribe(fetch = args.firstOrNull() == "fetch"))
        }
        "settings-resubscribe" -> resultJson(procedures().settingsResubscribe())
        "settings-unsubscribe" -> resultJson(procedures().settingsResubscribe(end = true))
        // monitor <group>... | monitor none: the groups of the user profile affiliated besides the base ones (§9.2.1.2).
        "monitor" -> {
            require(args.isNotEmpty() && ("none" !in args || args.size == 1)) { "usage: monitor <group>... | monitor none" }
            Engine.client!!.monitor(if (args == listOf("none")) emptyList() else args)
            JSONObject().put("monitored_groups", JSONArray(Engine.client!!.monitoredGroups))
                .put("affiliations", JSONObject(Engine.client!!.status.value.mcptt.affiliations))
        }
        // Affiliation of other users (§9.2.1.2 to §9.2.1.5): affiliation-subscribe <ID> [fetch], affiliation-unsubscribe <ID>,
        // affiliate-remote <ID> <group> affiliate|deaffiliate mandatory|negotiated, affiliation-accept [<group>...],
        // affiliation-decline.
        "affiliation-subscribe" -> {
            require(args.size in 1..2 && (args.size == 1 || args[1] == "fetch")) { "usage: affiliation-subscribe <MCPTT ID> [fetch]" }
            resultJson(procedures().affiliationSubscribe(args[0], fetch = args.getOrNull(1) == "fetch"))
        }
        "affiliation-unsubscribe" -> resultJson(procedures().affiliationUnsubscribe(args.single()))
        "affiliate-remote" -> {
            require(args.size == 4 && args[2] in setOf("affiliate", "deaffiliate") && args[3] in setOf("mandatory", "negotiated")) {
                "usage: affiliate-remote <MCPTT ID> <group> affiliate|deaffiliate mandatory|negotiated" }
            resultJson(procedures().affiliateRemote(args[0], args[1], affiliate = args[2] == "affiliate", negotiated = args[3] == "negotiated"))
        }
        "affiliation-accept" -> { procedures().answerAffiliationRequest(true, args.toSet()); proceduresJson() }
        "affiliation-decline" -> { procedures().answerAffiliationRequest(false); proceduresJson() }
        // Group dynamic data (§9.2.1.6): gdd-subscribe <group> [fetch] [status] [broadcast] [regroup] [call] [affiliated],
        // gdd-resubscribe <group>, gdd-unsubscribe <group>.
        "gdd-subscribe" -> {
            val items = args.drop(1).filter { it != "fetch" }
            require(args.isNotEmpty() && items.all { it in org.openmcx.client.body.GroupDynamicData.ITEMS }) {
                "usage: gdd-subscribe <group> [fetch] [status] [broadcast] [regroup] [call] [affiliated]" }
            resultJson(procedures().gddSubscribe(args[0], fetch = "fetch" in args.drop(1), items = items))
        }
        "gdd-resubscribe" -> resultJson(procedures().gddResubscribe(args.single()))
        "gdd-unsubscribe" -> resultJson(procedures().gddResubscribe(args.single(), end = true))
        "procedures" -> proceduresJson()
        // MCVideo affiliation (TS 24.281 §8.2.1.2 to §8.2.1.5), the MCVideo instance of the procedures above, as the
        // reference client's mcvideo-affiliate <group>, mcvideo-deaffiliate <group>, mcvideo-affiliation-accept
        // [<group>...], mcvideo-affiliation-decline: video-affiliate <group>, video-deaffiliate <group>,
        // video-affiliation-accept [<group>...], video-affiliation-decline, video-affiliation-subscribe <ID> [fetch],
        // video-affiliation-unsubscribe <ID>, video-affiliate-remote <ID> <group> affiliate|deaffiliate
        // mandatory|negotiated, video-procedures.
        "video-affiliate" -> videoAffiliation(args, affiliate = true)
        "video-deaffiliate" -> videoAffiliation(args, affiliate = false)
        "video-affiliation-accept" -> { videoProcedures().answerAffiliationRequest(true, args.toSet()); proceduresJson(org.openmcx.client.body.McService.MCVIDEO) }
        "video-affiliation-decline" -> { videoProcedures().answerAffiliationRequest(false); proceduresJson(org.openmcx.client.body.McService.MCVIDEO) }
        "video-affiliation-subscribe" -> {
            require(args.size in 1..2 && (args.size == 1 || args[1] == "fetch")) { "usage: video-affiliation-subscribe <MCVideo ID> [fetch]" }
            resultJson(videoProcedures().affiliationSubscribe(args[0], fetch = args.getOrNull(1) == "fetch"))
        }
        "video-affiliation-unsubscribe" -> resultJson(videoProcedures().affiliationUnsubscribe(args.single()))
        "video-affiliate-remote" -> {
            require(args.size == 4 && args[2] in setOf("affiliate", "deaffiliate") && args[3] in setOf("mandatory", "negotiated")) {
                "usage: video-affiliate-remote <MCVideo ID> <group> affiliate|deaffiliate mandatory|negotiated" }
            resultJson(videoProcedures().affiliateRemote(args[0], args[1], affiliate = args[2] == "affiliate", negotiated = args[3] == "negotiated"))
        }
        "video-procedures" -> proceduresJson(org.openmcx.client.body.McService.MCVIDEO)
        "import" -> { Provisioning(context).import(java.io.File(args[0]).readText()); Engine.restart(context); "imported" }
        // What the QR code scanner gives the app, as text: the same loading path without the camera.
        // An MCX Admin activation code and the account's password (slice F2), without the camera.
        "activate" -> { Engine.activate(context, args[0], args[1]); "activated" }
        "import-qr" -> { Provisioning(context).import(org.openmcx.client.provisioning.QrProfile.load(args.joinToString(" "))); Engine.restart(context); "imported" }
        "audio-next" -> { Engine.fileAudio?.nextSource = java.io.File(args[0]); args[0] }
        "history" -> JSONArray(Engine.history?.recent(args.firstOrNull()?.toInt() ?: 20)?.map {
            JSONObject().put("kind", it.kind).put("id", it.id).put("direction", it.direction).put("peer", it.peer)
                .put("group", it.group).put("summary", it.summary).put("at", it.at)
        } ?: emptyList<JSONObject>())
        "telecom" -> JSONObject().put("error", Engine.telecom?.lastError).put("speaker", Engine.telecom?.speaker?.value)
            .put("endpoints", JSONArray(Engine.telecom?.endpointNames ?: emptyList<String>())).put("last_change", Engine.telecom?.lastEndpointResult)
            .put("audio", audioState())
        "location" -> JSONArray(Engine.locations.map { l ->
            JSONObject().put("service", l.service.lower).put("configured", l.reporter.configured).put("emergency", l.reporter.emergency)
                .put("triggers", JSONArray(l.reporter.configuration.triggers.map { "${it.id}:${it.kind}" }))
                .put("pending", JSONArray(l.reporter.pending.toList()))
                .put("sent", JSONArray(l.sent.map { r -> JSONObject().put("id", r.id).put("triggers", JSONArray(r.triggers))
                    .put("emergency", r.emergency).put("coordinate", r.location.coordinate != null)
                    .put("lat", r.location.coordinate?.lat).put("lon", r.location.coordinate?.lon)
                    .put("ecgi", r.location.servingEcgi).put("ncgi", r.location.servingNcgi).put("timestamp", r.location.timestamp) }))
                .put("events", JSONArray(l.events.toList())).put("last_request", l.lastRequestResult)
        })
        // location-request <mcptt|mcdata|mcvideo> <target MC ID>
        "location-request" -> {
            val l = Engine.locations.firstOrNull { it.service.lower == args[0] } ?: throw IllegalStateException("no ${args[0]} location client")
            JSONObject().put("request_id", l.request(listOf(args[1]))).put("result", l.lastRequestResult)
        }
        "located" -> JSONObject(Engine.locations.associate { l -> l.service.lower to JSONObject(l.located.value.mapValues { (_, u) ->
            JSONObject().put("lat", u.latitude).put("lon", u.longitude).put("cell", u.servingCell).put("timestamp", u.timestamp) }) })
        "device-location" -> JSONObject().put("fix", Engine.deviceLocation?.lastFix?.let {
                JSONObject().put("lat", it.latitude).put("lon", it.longitude).put("accuracy", it.accuracy).put("provider", it.provider).put("time", it.time) })
            .put("radio", JSONObject(Engine.deviceLocation?.radio?.mapKeys { it.key.name } ?: emptyMap<String, String>()))
            .put("error", Engine.deviceLocation?.lastError)
        "mic-test" -> micTest(args.getOrNull(0) ?: "voice", args.getOrNull(1)?.toDouble() ?: 3.0, args.getOrNull(2) == "ns")
        "speaker" -> { Engine.telecom?.setSpeaker(args.firstOrNull() != "off"); "requested" }
        "refresh" -> { Engine.client!!.refreshNow(args.firstOrNull() ?: "register"); "ok" }
        "drop-flow" -> { Engine.client!!.reconnect("dropped by the debug endpoint"); "ok" }
        "sds" -> sds(args, group = false)
        "sds-group" -> sds(args, group = true)
        "display" -> (Engine.mcdata ?: throw IllegalStateException("MCData not provisioned")).display(java.util.UUID.fromString(args[0]))
        // The MCData media plane (MSRP; the phone is the active endpoint). Targets are an MCData ID or group=<group>.
        // TS 24.282 §9.2.3.2.3: sds-media <target> <text…> [--disposition none|delivery|read|delivery-read]
        "sds-media" -> sdsMedia(args)
        // §9.2.4.2.3: sds-session <target> [emergency|imminent] [alert] | rejoin (the last ad hoc group one, §24.2.5) | send [delivery|read|both] <text…> | close [all]
        "sds-session" -> sdsSession(args)
        // §6.2.8: sds-session-priority emergency|imminent on|off [alert] (a re-INVITE in the open session; "alert": the
        // emergency alert raised or cancelled with it)
        "sds-session-priority" -> mediaJson(media().setPriority(args[0] == "emergency", args.getOrNull(1) != "off",
            cancelAlert = "alert" in args, alert = "alert" in args))
        // §10.2.5.2.3: fd-media [conversation=|reply=|app=|ext-app=] <target> <path on the device> [name=<name>] [type=<MIME>] [mandatory] [completed] [emergency|imminent]
        "fd-media" -> fdMedia(args)
        // §10.2.5.2.4 7): fd-media-answer accept|decline|defer [<id>]; fd-media-policy ask|accept|decline
        "fd-media-answer" -> media().answerFile(args[0], args.getOrNull(1)?.toInt())
        "fd-media-policy" -> { val p = args[0]; require(p in setOf("ask", "accept", "decline")); media().fileDecision = { p }; p }
        "mcdata-media" -> JSONArray(media().communications.value.map(::mediaJson))
        // RFC 4975 §14: mcdata-msrps [on|off]: this phone's own MCData media offers ask for MSRP over TLS (TCP/TLS/MSRP,
        // its certificate's a=fingerprint); without an argument, the setting.
        "mcdata-msrps" -> {
            args.firstOrNull()?.let { require(it in setOf("on", "off")) { "on|off" }; media().msrps = it == "on" }
            JSONObject().put("msrps", media().msrps).put("fingerprint", media().fingerprint ?: JSONObject.NULL)
        }
        // TS 24.282 §18.3 (the Linux client's commands): mcdata-pre-establish | mcdata-pre-release | mcdata-pre-session;
        // while established, sds-media and sds-session go over it by REFER (§9.2.5).
        // TS 24.379 §8 (the Linux client's commands): pre-establish [implicit] | pre-session-modify [implicit|explicit]
        // [update] | pre-session-release | pre-session; while established, calls go over it by REFER (§10.1.1.2.2.1 ...).
        "pre-establish" -> mcpttPreJson(mcptt().preSession.establish(implicitFloor = "implicit" in args))
        "pre-session-modify" -> mcpttPreJson(mcptt().preSession.modify(
            implicitFloor = if ("implicit" in args) true else if ("explicit" in args) false else null, update = "update" in args))
        "pre-session-release" -> mcpttPreJson(mcptt().preSession.release())
        "pre-session" -> mcptt().preSession.status.value?.let(::mcpttPreJson) ?: JSONObject.NULL
        // TS 24.281 §8: video-pre-establish | video-pre-release | video-pre-session (mcvideo.pre_established provisioned).
        "video-pre-establish" -> videoPreJson(mcvideo().preSession.establish())
        "video-pre-release" -> videoPreJson(mcvideo().preSession.release())
        "video-pre-session" -> mcvideo().preSession.status.value?.let(::videoPreJson) ?: JSONObject.NULL
        "mcdata-pre-establish" -> preJson(media().preSession.establish())
        "mcdata-pre-release" -> preJson(media().preSession.release())
        "mcdata-pre-session" -> media().preSession.status.value?.let(::preJson) ?: JSONObject.NULL
        // §13.2.4-§13.2.6: mcdata-release extend | now [reason…] | intent [query] [reason…] | accept | reject
        "mcdata-release" -> {
            val query = args.getOrNull(1) == "query"
            val reason = args.drop(if (query) 2 else 1).joinToString(" ").ifBlank { null }
            JSONObject().put("status", media().release(args[0], reason, query))
        }
        // IP connectivity, enhanced status, the message store, ad hoc and alias media (TS 24.282 §20, §14, §21, §24): McdataCommands.kt.
        in McdataCommands.NAMES -> McdataCommands.execute(cmd, args)
        "events" -> JSONArray(Engine.log.last(args.firstOrNull()?.toInt() ?: 50))
        // File distribution. Paths are on the device (adb push to /data/local/tmp, then chmod 644).
        "fd-send" -> fdSend(args, group = false)
        "fd-send-group" -> fdSend(args, group = true)
        "fd-download" -> fdJson(fd().download(args[0]))
        "fd-reject" -> fdJson(fd().reject(args[0]))
        "fd-cancel" -> { fd().cancel(args[0]); "ok" }
        // TS 24.282 §9.2.1.2 7), 8): mcdata-apps [<Application ID>|<Extended application ID>...]: the phone's applications
        "mcdata-apps" -> Engine.mcdata!!.applications.let { a ->
            if (args.isNotEmpty()) { a.ids = args.mapNotNull { it.toIntOrNull() }.toSet(); a.extended = args.filter { it.toIntOrNull() == null && it != "none" }.toSet() }
            JSONObject().put("applications", JSONArray(a.ids)).put("extended_applications", JSONArray(a.extended))
        }
        // §9.2.1.2 3), 4): mcdata-threads: the conversations and their messages
        "mcdata-threads" -> JSONObject(Engine.mcdata!!.threads.all().entries.associate { (conversation, messages) ->
            conversation.toString() to JSONArray(messages.map { JSONObject().put("message_id", it.messageId.toString()).put("in_reply_to", it.inReplyTo?.toString() ?: JSONObject.NULL) }) })
        "fd-files" -> JSONArray(fd().records.value.map(::fdJson))
        "fd-discover" -> fd().discover(args.firstOrNull())
        // TS 24.282 §6.2.2.4, §13.2.5.3.2.1, §13.2.4.5.2.2, §13.2.6.3.2.1, §13.2.6.3.2.3: the release of an FD over HTTP.
        "fd-terminate" -> fdJson(fd().terminate(args[0], "cancel"))
        "fd-release" -> fdJson(fd().terminate(args[0], "release"))
        "fd-extend" -> fdJson(fd().terminate(args[0], "extend"))
        "fd-release-intent" -> fdJson(fd().terminate(args[0], "release-intent", reason = args.drop(1).joinToString(" ").ifBlank { null }))
        "fd-extension-response" -> fdJson(fd().terminate(args[1], "extension-response", accept = args[0] == "accept"))
        "fd-config" -> Engine.client!!.config.mcdata!!.fd.let { c ->
            JSONObject().put("content_server", c.contentServer).put("service_max_bytes", c.serviceMaxBytes)
                .put("user_max_bytes", c.userMaxBytes).put("device_max_bytes", c.deviceMaxBytes)
                .put("tdu2_seconds", c.tdu2Seconds).put("transfer_timeout_ms", c.transferTimeoutMs)
        }
        // Open a file in the phone's viewer, as the Open button does (for screenshots).
        "fd-open" -> {
            val record = fd().record(args[0]) ?: throw IllegalArgumentException("no file ${args[0]}")
            val intent = AttachmentFiles.viewIntent(context, record) ?: throw IllegalStateException("${record.metadata.name} is not openable")
            withContext(Dispatchers.Main) { context.startActivity(intent) }
            intent.type ?: ""
        }
        // MCVideo private calls.
        "video-call" -> videoJson(mcvideo().privateCall(Engine.mcvideoId(args[0]),
            if ("manual" in args) Commencement.MANUAL else Commencement.AUTOMATIC, transmissionControl = "notc" !in args,
            emergency = "emergency" in args, implicit = "implicit" in args, alert = "alert" in args))
        // video-emergency on|off [alert | alert=<MCVideo ID>]: with alert, this user's emergency alert is raised or cancelled
        // too; with alert=, the cancellation cancels that user's. Off outside a call ends the MCVideo emergency state.
        "video-emergency" -> if (args.firstOrNull() == "off" && mcvideo().active == null) { mcvideo().clearEmergencyState(); "cleared" }
        else { mcvideo().setPriority(emergency = true, enabled = args.firstOrNull() != "off",
            cancelAlertOf = args.firstOrNull { it.startsWith("alert=") }?.removePrefix("alert="), alert = "alert" in args)
            mcvideo().active?.priority ?: "none" }
        // TS 24.281 §22.2.2.1.1: video-adhoc <MCVideo ID>... | criteria=<criteria> [emergency|imminent] [implicit]
        "video-adhoc" -> videoJson(mcvideo().adhocCall(args.filter { it.startsWith("sip:") }.map { Engine.mcvideoId(it) },
            args.firstOrNull { it.startsWith("criteria=") }?.removePrefix("criteria="),
            when { "emergency" in args -> "emergency"; "imminent" in args -> "imminent"; else -> "normal" }, implicit = "implicit" in args))
        // §22.2.3.1.1: release the ad hoc group call for everyone; video-hangup leaves it (§22.2.4.1.1).
        "video-adhoc-release" -> { mcvideo().hangup(releaseForAll = true); "released" }
        "video-rejoin" -> videoJson(mcvideo().rejoin())
        // TS 24.281 §7.2.3: video-settings-publish [remove]
        "video-settings-publish" -> JSONObject().put("status", mcvideo().publishSettings(remove = args.firstOrNull() == "remove"))
        // §8.2.1.6: video-gdd-subscribe <group> [fetch] [status] [broadcast] [regroup] [call] [affiliated];
        // video-gdd-resubscribe <group>; video-gdd-unsubscribe <group>; video-gdd [group]
        "video-gdd-subscribe" -> JSONObject().put("status", mcvideo().subscribeGdd(args[0], "fetch" in args,
            org.openmcx.client.mcvideo.GroupDynamicData.Item.entries.filter { it.name.lowercase() in args }))
        "video-gdd-resubscribe" -> JSONObject().put("status", mcvideo().refreshGdd(args[0], resubscribe = true))
        "video-gdd-unsubscribe" -> JSONObject().put("status", mcvideo().refreshGdd(args[0], resubscribe = false))
        "video-gdd" -> JSONObject(mcvideo().groupDynamicData.filterKeys { args.isEmpty() || it == args[0] }.mapValues { (_, d) ->
            JSONObject().put("status", d.status).put("modified_by", d.modifiedBy).put("call_ongoing", d.callOngoing)
                .put("broadcast_alias", d.broadcastAlias).put("regroup_alias", d.regroupAlias)
                .put("members", JSONArray(d.members.map { m -> JSONObject().put("id", m.id).put("clients", JSONArray(m.clients)) }))
        })
        "video-rejoinable" -> JSONObject().put("session", mcvideo().rejoinable?.first).put("group", mcvideo().rejoinable?.second)
            .put("type", mcvideo().rejoinable?.third)
        // §9.2.5.2.1: video-imminent-cancel [group]
        "video-imminent-cancel" -> JSONObject().put("state", mcvideo().cancelImminent(args.firstOrNull() ?: videoGroup()))
        "video-imminent" -> { mcvideo().setPriority(emergency = false, enabled = args.firstOrNull() != "off"); mcvideo().active?.priority ?: "none" }
        // video-chat [group] [emergency [alert] | imminent]
        "video-chat" -> videoJson(mcvideo().joinChat(args.firstOrNull { it.startsWith("sip:") } ?: Engine.client!!.config.mcvideo!!.chatGroups.first(),
            when { "emergency" in args -> "emergency"; "imminent" in args -> "imminent"; else -> "normal" }, alert = "alert" in args))
        // video-alert on|off [latitude longitude] [group]: without coordinates the phone's own location is used; off ...
        // emergency: the group's emergency state is cancelled too (§11.2.1.2 5)).
        "video-alert" -> {
            val on = args.firstOrNull() != "off"
            val numbers = args.drop(1).mapNotNull { it.toDoubleOrNull() }
            val group = args.firstOrNull { it.startsWith("sip:") && !it.contains(".mcvideo@") } ?: videoGroup()
            // "for <MCVideo ID>": cancel that user's alert (an authorised user).
            val of = args.indexOf("for").takeIf { it >= 0 }?.let { args[it + 1] }
            val location = if (!on) null else if (numbers.size == 2) org.openmcx.client.mcvideo.EmergencyLocation(numbers[0], numbers[1])
                else Engine.currentLocation(context)
            mcvideo().sendAlert(group, on, location, of, cancelEmergency = !on && "emergency" in args)
            JSONObject().put("alerting", JSONArray(mcvideo().alerting.value)).put("latitude", location?.latitude).put("longitude", location?.longitude)
        }
        // server-address <ip or host>   or   server-address reset
        "server-address" -> JSONObject().put("result", Engine.setServerAddress(context, args.firstOrNull()?.takeIf { it != "reset" }))
            .put("current", Engine.serverAddress.current).put("profile", Engine.serverAddress.profile).put("edited", Engine.serverAddress.edited)
        // The emergency alert of the Call tab: alert on|off [mcptt|mcdata|video]
        "alert" -> JSONObject().put("result", Engine.emergencyAlert(args.firstOrNull() != "off", args.getOrNull(1))).put("state", alertState())
        // adhoc-alert <criteria> [mcptt|mcdata|video]   or   adhoc-alert cancel   or   adhoc-alert cancel <originator> [<ad hoc group>]
        // (TS 24.379 §12.1A.1.2 4) e), TS 24.281 §12.1A.1.2: another user's ad hoc alert, of the service of the ID)
        // or   TS 24.281 §12.1A.1.4, TS 24.282 §16.2A.1.4: adhoc-alert modify <criteria> [video|mcdata]
        "adhoc-alert" -> if (args.firstOrNull() == "modify") {
            val of = if (args.getOrNull(2) == "mcdata") org.openmcx.client.location.LocationService.MCDATA else org.openmcx.client.location.LocationService.MCVIDEO
            val handler = Engine.alertHandlers.firstOrNull { it.service == of } ?: throw IllegalStateException("$of not provisioned")
            handler.modifyAdhoc(args[1], Engine.positionOverride ?: Engine.currentLocation(context))
            JSONObject().put("criteria", args[1]).put("state", alertState())
        } else if (args.firstOrNull() == "cancel" && args.size > 1) {
            val of = if (".mcvideo@" in args[1]) org.openmcx.client.location.LocationService.MCVIDEO
                else if (".mcdata@" in args[1]) org.openmcx.client.location.LocationService.MCDATA else org.openmcx.client.location.LocationService.MCPTT
            val handler = Engine.alertHandlers.firstOrNull { it.service == of } ?: throw IllegalStateException("$of not provisioned")
            handler.cancelAdhoc(args[1], args.getOrNull(2))
            Engine.alertsChanged()
            JSONObject().put("cancel-requested", args[1]).put("state", alertState())
        } else if (args.firstOrNull() == "cancel") {
            val done = Engine.alertHandlers.filter { it.adhoc.value != null }.map { h -> h.service.lower to runCatching { h.cancelAdhoc() }.exceptionOrNull()?.message }
            Engine.alertsChanged()
            JSONObject().put("cancelled", JSONObject(done.toMap())).put("state", alertState())
        } else JSONObject().put("result", Engine.adhocAlert(args[0], args.getOrNull(1))).put("state", alertState())
        "alert-cancel-of" -> JSONObject().put("result", Engine.cancelAlertOf(args[0])).put("state", alertState())
        "alerts" -> alertState()
        // location-position <lat> <lon>   or   location-position clear: stand in for the phone's position.
        "location-position" -> {
            val point = if (args.firstOrNull() == "clear") null else org.openmcx.client.location.Point.at(args[0].toDouble(), args[1].toDouble(), null, 10.0)
            Engine.positionOverride = point?.let { org.openmcx.client.mcvideo.EmergencyLocation(args[0].toDouble(), args[1].toDouble()) }
            Engine.deviceLocation?.override = point
            JSONObject().put("position", point?.let { JSONObject().put("lat", it.lat).put("lon", it.lon) })
        }
        // Location rules (TS 24.379 §9A.2.1.4, §9.2.1.7; TS 24.282 §22.2.1.4, §8.2.6.2): what each service's rules hold.
        "location-rules" -> locationRulesJson()
        // affiliate|deaffiliate <group> [mcptt|mcdata|mcvideo]: the user's affiliation status change (§9.2.1.2,
        // TS 24.282 §8.2.2), refused outside the group's geographic area (§9.2.1.7.3) or while a locking rule holds it.
        "affiliate", "deaffiliate" -> {
            val service = serviceOf(args.getOrNull(1))
            Engine.client!!.locationRules.userAffiliation(service, args[0], cmd == "affiliate")
            JSONObject().put("affiliations", JSONObject(affiliationsOf(service))).put("rules", locationRulesJson())
        }
        // seal start|stop|offline|online|status: the SEAL location management client (TS 24.545 §6.2.2, §6.2.20).
        "seal" -> {
            val seal = Engine.client!!.seal
            when (args.firstOrNull() ?: "status") {
                "start" -> seal.start()
                "stop" -> seal.stop()
                "offline" -> seal.offline()
                "online" -> seal.online()
                "status" -> {}
                else -> throw IllegalArgumentException("usage: seal start|stop|offline|online|status")
            }
            sealJson()
        }
        "video-alerts" -> JSONObject(mcvideo().alerts.value.mapValues { (_, a) ->
            JSONObject().put("group", a.group).put("latitude", a.location?.latitude).put("longitude", a.location?.longitude)
        })
        "video-tamper-pck" -> { mcvideo().tamperNextPck = true; "next PCK tampered" }
        // TS 33.180 §5.2.8.2: video-pck-kms <KMS URI>: the next PCK names that receiver KMS (the key still under this
        // client's KMS), to see the server's KMS Redirect Response and the call keyed again.
        // TS 33.180 §5.2.8.2.5: mcdata-pck-kms <KMS URI>: the next MCData PCK's receiver KMS named so, to see a KMS Redirect Response
        "mcdata-pck-kms" -> { Engine.client!!.mcdataProtection!!.mislabelNextPckKms = args[0]; "next MCData PCK's receiver KMS ${args[0]}" }
        "video-pck-kms" -> { mcvideo().mislabelNextPckKms = args[0]; "next PCK's receiver KMS ${args[0]}" }
        "keys" -> JSONObject().put("kms", Engine.client?.keysOf(org.openmcx.client.body.McService.MCPTT)?.kms?.kmsUri)
            .put("csk_id", Engine.client?.cskOf(org.openmcx.client.body.McService.MCPTT)?.csbId)
            // TS 33.180 annex E.6.10: the CSK's Expiry time (Unix seconds, 0: none), for the CSK renewal scenario.
            .put("csk_expiry", Engine.client?.cskOf(org.openmcx.client.body.McService.MCPTT)?.properties?.expiry ?: 0)
            .put("identity", Engine.client?.keysOf(org.openmcx.client.body.McService.MCPTT)?.identity)
            .put("group_keys", JSONObject(mcptt().groupKeyIds))
            .put("signed_kms_exchange", Engine.client?.keysOf(org.openmcx.client.body.McService.MCPTT)?.signedExchange)
            .put("transport_keys", JSONObject(Engine.transportKeySummary.mapValues { JSONArray(it.value.sorted()) }))
            .put("xml_protection", xmlProtectionJson())
            .put("mcdata_protection", mcdataProtectionJson())
        "video-keys" -> JSONObject().put("kms", Engine.client?.videoKeys?.kms?.kmsUri).put("csk_id", Engine.client?.videoCsk?.csbId)
            .put("csk_expiry", Engine.client?.videoCsk?.properties?.expiry ?: 0)
            .put("identity", Engine.client?.videoKeys?.identity).put("group_keys", JSONObject(mcvideo().groupKeyIds))
        "video-push" -> videoJson(mcvideo().push(Engine.mcvideoId(args[0])))
        "video-pull" -> videoJson(mcvideo().pull(Engine.mcvideoId(args[0])))
        "video-ambient" -> videoJson(mcvideo().ambient(Engine.mcvideoId(args[0]), local = args.getOrNull(1) == "local"))
        "video-push-server" -> videoJson(mcvideo().pushToServer())
        "video-pull-server" -> videoJson(mcvideo().pullFromServer(args[0]))
        "video-remote" -> { mcvideo().remoteTransmission(args[0], args.getOrNull(1) != "stop"); "requested" }
        "video-recordings" -> JSONArray(mcvideo().recordings.value)
        "video-group" -> videoJson(mcvideo().groupCall(args.firstOrNull { it.startsWith("sip:") } ?: videoGroup(),
            when { "emergency" in args -> "emergency"; "imminent" in args -> "imminent"; else -> "normal" }, implicit = "implicit" in args,
            alert = "alert" in args))
        // TS 24.581 §6.2.4.9.3 and §6.2.5.5.3: the queue position while queued; stop receiving the current transmission.
        "video-queue-position" -> JSONObject().put("sent", mcvideo().queuePosition()).put("position", mcvideo().active?.media?.control?.queuePosition)
        "video-reception-end" -> JSONObject().put("sent", mcvideo().endReception())
        // TS 24.581 §6.2.5.3.3: the user asks to receive the current transmission (false: nothing to receive).
        "video-receive" -> mcvideo().receive()
        "video-profile" -> JSONObject().put("priority", mcvideo().configuredPriority)
            .put("private_call_kms", JSONObject(mcvideo().readProfile()?.privateCallKms ?: emptyMap<String, String>()))
        "video-transmit" -> videoTransmit(args.getOrNull(0)?.toDouble() ?: 5.0)
        "video-release" -> { mcvideo().stopTransmit(); "ok" }
        "video-hangup" -> { mcvideo().hangup(); "released" }
        "video-answer" -> mcvideo().answer()
        "video-decline" -> mcvideo().reject()
        "video-answer-mode" -> { mcvideo().answerMode = args[0]; args[0] }
        "video-camera" -> {
            // Choose the camera; during a transmission the switch happens at once.
            val video = Engine.video!!
            if ((args.firstOrNull() == "front") != video.useFrontCamera) video.flip()
            JSONObject().put("selected", if (video.useFrontCamera) "front" else "back").put("active", video.activeCamera)
        }
        // TS 24.281 §9.2.4: video-remote-select <MCVideo ID> <group>; the user's own choice: video-select <group>
        "video-remote-select" -> {
            require(args.size == 2) { "usage: video-remote-select <MCVideo ID> <group>" }
            resultJson(mcvideo().groupSelection.changeSelectedGroup(Engine.mcvideoId(args[0]), args[1]))
        }
        "video-select" -> { mcvideo().groupSelection.select(args.single()); args.single() }
        "video-selection" -> videoSelectionJson()
        "video-status" -> JSONObject().put("active", mcvideo().active?.let(::videoJson)).put("alerting", JSONArray(mcvideo().alerting.value)).put("decoded", Engine.video?.decoded?.get())
            .put("camera", Engine.video?.activeCamera).put("camera_frames", Engine.video?.activeCameraFrames).put("camera_switches", Engine.video?.switches?.get())
            .put("sending", Engine.video?.sending).put("device_orientation", Engine.video?.deviceOrientation)
            .put("remote_size", Engine.video?.remoteSize?.value?.let { "${it.width}x${it.height}" })
            .put("error", Engine.video?.lastError).put("history", JSONArray(mcvideo().history.map(::videoJson)))
            // TS 24.281 §22.2.7.1 1): the ad hoc group call redirections the user was told of.
            .put("adhoc_redirections", JSONArray(mcvideo().redirections.value.map { r -> JSONObject().put("group", r.group)
                .put("partner", r.partner).put("primary", r.primary).put("in_call", r.inCall) }))
            // TS 24.281 §21.2.1.3 1), 4): the regroups the user was told of, which this client is affiliated with.
            .put("regroups", JSONArray(mcvideo().regroups.regroups.value.values.map { r -> JSONObject().put("uri", r.uri)
                .put("preconfigured", r.preconfigured).put("groups", JSONArray(r.groups)).put("users", JSONArray(r.users)) }))
        "video-hashes" -> (mcvideo().active ?: mcvideo().history.lastOrNull())?.media?.stats?.let {
            JSONObject().put("sent", JSONObject(it.sent.toMap())).put("received", JSONObject(it.received.toMap()))
        } ?: JSONObject()
        "fd-hash" -> fd().record(args[0])?.localPath?.let { FdService.sha256(java.io.File(it)) }
            ?: throw IllegalStateException("no local file for ${args[0]}")
        else -> throw IllegalArgumentException("unknown command: $cmd")
    }

    /**
     * The signalling protection of each service (its service configuration: "confidentiality", "integrity", null before
     * it is read), the CSK of each service, and what the protection did: XML bodies encrypted, decrypted, signed and
     * verified, received messages refused, messages not sent, MCData signalling sealed and opened.
     */
    private fun xmlProtectionJson(): Any {
        val client = Engine.client ?: return JSONObject.NULL
        val p = client.protection
        val services = JSONObject()
        for (service in org.openmcx.client.body.McService.entries) {
            val name = service.name.lowercase()
            val configured = when (service) {
                org.openmcx.client.body.McService.MCPTT -> client.config.mcptt != null
                org.openmcx.client.body.McService.MCDATA -> client.config.mcdata != null
                org.openmcx.client.body.McService.MCVIDEO -> client.config.mcvideo != null
            }
            if (!configured) continue
            val document = client.serviceProtection[name]
            services.put(name, JSONObject()
                .put("confidentiality", document?.first ?: JSONObject.NULL).put("integrity", document?.second ?: JSONObject.NULL)
                .put("csk_id", client.cskOf(service)?.csbId ?: JSONObject.NULL)
                .put("csk_expiry", client.cskOf(service)?.properties?.expiry ?: 0)
                .put("replaced_csk_id", client.replacedCskOf(service)?.csbId ?: JSONObject.NULL))
        }
        return JSONObject().put("services", services).put("encrypted", p.xmlEncrypted.get()).put("decrypted", p.xmlDecrypted.get())
            .put("signed", p.xmlSigned.get()).put("verified", p.xmlVerified.get()).put("refused", p.xmlRefused.get())
            .put("not_sent", p.notSent.get()).put("signalling_sealed", p.signallingSealed.get())
            .put("signalling_opened", p.signallingOpened.get())
            .put("signalling_protection", p.signallingKey() != null)
    }

    /** MCData payload protection: enabled, payload authentication, PCK contexts, payloads sealed/opened/signed/verified. */
    private fun mcdataProtectionJson(): Any {
        val p = Engine.client?.mcdataProtection ?: return JSONObject.NULL
        return JSONObject().put("enabled", p.protectsPayload).put("authenticate_payload", p.authenticates)
            .put("pck_contexts", p.pckContexts).put("sealed", p.sealed.get()).put("opened", p.opened.get())
            .put("signed", p.signed.get()).put("verified", p.verified.get()).put("failures", p.failures.get())
            // TS 24.282 §24.1: each ad hoc group's preconfigured group, and the GMK-ID held of each such group (null: none yet).
            .put("adhoc_security", JSONObject(p.adhocSecurity.mapValues { it.value ?: JSONObject.NULL }))
            .put("adhoc_key_ids", JSONObject(p.adhocKeyIds.mapValues { it.value ?: JSONObject.NULL }))
            .put("adhoc_determined", Engine.mcdata?.lastDetermination?.let { d -> JSONObject().put("status", d.status)
                .put("group", d.group).put("preconfigured_group", d.preconfiguredGroup).put("criteria", d.criteria) } ?: JSONObject.NULL)
    }

    /** Open a flow to the SIP core with the provisioned TLS identity and send one unauthenticated REGISTER. */
    private suspend fun sipProbe(): Any {
        val provisioning = Provisioning(context)
        val config = provisioning.config()
        val ssl = if (config.sip.transport == "TLS") provisioning.sslContext() else null
        val connection = SocketConnector(config.sip.transport, ssl).connect(config.sip.proxy, config.sip.proxyPort)
        connection.use {
            val user = UserAgent(CoroutineScope(Dispatchers.IO), UaIdentity(config.sip.publicUserId, config.sip.privateUserId,
                config.sip.password, config.domain, "urn:uuid:00000000-0000-0000-0000-000000000000"))
            val request = user.newRequest("REGISTER", "sip:${config.domain}", NameAddr(config.sip.publicUserId))
            request.headers.add("Via", "SIP/2.0/${connection.transport} ${connection.localHost}:${connection.localPort};branch=${user.newBranch()};rport")
            request.headers.add("Expires", "0")
            connection.output.write(request.encode()); connection.output.flush()
            val framer = StreamFramer()
            val buffer = ByteArray(8192)
            while (true) {
                val n = connection.input.read(buffer)
                if (n < 0) throw IllegalStateException("closed by the SIP core")
                val message = framer.feed(buffer, n).filterIsInstance<Framed.Message>().firstOrNull()?.message ?: continue
                return JSONObject().put("local", "${connection.localHost}:${connection.localPort}")
                    .put("response", message.startLine()).put("challenge", message.headers["WWW-Authenticate"] ?: message.headers["Proxy-Authenticate"])
            }
        }
    }

    private fun mcptt(): McpttService = Engine.mcptt ?: throw IllegalStateException("MCPTT not provisioned")

    /** The chat group last joined from this endpoint, for `rejoin`. */
    @Volatile private var lastChat: String? = null

    /** The regroups notified (TS 24.379 §16.2.1.3) and the last regroup and temporary group requests. */
    private fun regroupsJson(): JSONObject {
        val state = Engine.mcptt?.regroups?.state?.value ?: return JSONObject()
        return JSONObject().put("regroups", JSONObject(state.regroups.mapValues { (_, r) ->
            JSONObject().put("preconfigured", r.preconfigured).put("groups", JSONArray(r.groups)).put("users", JSONArray(r.users))
                .put("temporary", r.temporary)
        })).put("notifications", state.notifications)
            .put("last_request", state.lastRequest?.let(::resultJson) ?: JSONObject.NULL)
            .put("last_temporary", state.lastTemporary?.let(::resultJson) ?: JSONObject.NULL)
    }

    private fun procedures(): org.openmcx.client.client.ServiceProcedures =
        Engine.client?.procedures ?: throw IllegalStateException("MCPTT not provisioned")

    /** The MCVideo instance of the same procedures (TS 24.281 §7.2.3, §7.2.4, §8.2.1.2 to §8.2.1.6). */
    private fun videoProcedures(): org.openmcx.client.client.ServiceProcedures =
        Engine.client?.videoProcedures ?: throw IllegalStateException("MCVideo not provisioned")

    /**
     * TS 24.281 §8.2.1.2: `video-affiliate <group>` / `video-deaffiliate <group>`: the client's interest in that one
     * MCVideo group added or removed, the others kept (the PUBLISH lists every group still wanted; Expires 0 when none
     * is left, step 4). De-affiliating from a group not affiliated is an error, as the reference client's.
     */
    private suspend fun videoAffiliation(args: List<String>, affiliate: Boolean): JSONObject {
        val client = Engine.client ?: throw IllegalStateException("not started")
        val video = org.openmcx.client.body.McService.MCVIDEO
        require(args.size == 1) { "usage: video-${if (affiliate) "" else "de"}affiliate <group>" }
        if (!client.status.value.mcvideo.authorised) throw IllegalStateException("MCVideo not authorised")
        val group = args[0]
        val affiliated = org.openmcx.client.body.Affiliation.counts(client.status.value.mcvideo.affiliations[group])
        if (!affiliate && !affiliated) throw IllegalStateException("not affiliated to $group")
        // §8.2.1.2, §8.2.1.7.3: refused while a rule holds the group, or outside its geographic area.
        client.locationRules.userAffiliation(video, group, affiliate)
        return JSONObject().put("affiliations", JSONObject(client.status.value.mcvideo.affiliations))
            .put("wanted_groups", JSONArray(client.wantedGroups(video)))
    }

    /**
     * The call's implicit floor request (TS 24.380 §14.2.5): `implicit` (with `granted`, "mc_granted" in the offer,
     * §14.2.4), `explicit`, or the configured choice; a `.wav` argument is what its talk burst sends once granted.
     */
    private fun implicitChoice(args: List<String>): McpttService.Implicit? {
        args.firstOrNull { it.endsWith(".wav") }?.let { Engine.fileAudio?.nextSource = java.io.File(it) }
        return when {
            "implicit" in args -> McpttService.Implicit(true, "granted" in args)
            "explicit" in args -> McpttService.Implicit(false, false)
            else -> null
        }
    }

    private fun resultJson(r: org.openmcx.client.client.ProcedureResult): JSONObject = JSONObject()
        .put("action", r.action).put("status", r.status).put("warning", r.warning ?: JSONObject.NULL)

    /**
     * The state of the service settings and affiliation procedures (keys as the reference client's status):
     * service_settings, settings_subscribed, settings_publication, target_affiliations, remote_affiliation,
     * affiliation_command (the pending §9.2.1.5 request), last_affiliation_answer, group_dynamic_data, monitored_groups.
     */
    private fun proceduresJson(service: org.openmcx.client.body.McService = org.openmcx.client.body.McService.MCPTT): JSONObject {
        val client = Engine.client ?: return JSONObject()
        val p = client.proceduresOf(service)?.state?.value ?: return JSONObject()
        return JSONObject()
            .put("service_settings", JSONObject(p.serviceSettings.mapValues { (_, c) ->
                JSONObject().put("answer_mode", c.answerMode).put("profile_index", c.profileIndex)
                    .put("multiplex_support", c.multiplexSupport).put("own", c.own) }))
            .put("settings_subscribed", p.settingsSubscribed)
            .put("settings_subscription", p.settingsSubscription?.let(::resultJson) ?: JSONObject.NULL)
            .put("settings_publication", p.settingsPublication?.let(::resultJson) ?: JSONObject.NULL)
            .put("answer_mode", client.answerModeOf(service))
            .put("target_affiliations", JSONObject(p.targetAffiliations.mapValues { (_, t) ->
                JSONObject().put("subscribed", t.subscribed).put("status", t.status).put("notifications", t.notifications)
                    .put("clients", JSONObject(t.clients.mapValues { JSONObject(it.value) })) }))
            .put("remote_affiliation", p.remoteAffiliation?.let(::resultJson) ?: JSONObject.NULL)
            .put("affiliation_command", p.affiliationRequest?.let {
                JSONObject().put("from", it.from).put("affiliate", JSONArray(it.affiliate)).put("de-affiliate", JSONArray(it.deaffiliate)) }
                ?: JSONObject.NULL)
            .put("last_affiliation_answer", p.lastAffiliationAnswer ?: JSONObject.NULL)
            .put("group_dynamic_data", JSONObject(p.groupDynamicData.mapValues { (_, g) ->
                JSONObject().put("subscribed", g.subscribed).put("subscription_status", g.status).put("notifications", g.notifications)
                    .put("group_status", g.data?.groupStatus).put("modified_by", g.data?.modifiedBy)
                    .put("broadcast_alias", g.data?.broadcastAlias).put("regroup_alias", g.data?.regroupAlias)
                    .put("call_ongoing", g.data?.callOngoing ?: JSONObject.NULL)
                    .put("members", JSONArray(g.data?.members?.map { m ->
                        JSONObject().put("id", m.id).put("clients", JSONArray(m.clients)).put("functional_aliases", JSONArray(m.functionalAliases)) }
                        ?: emptyList<JSONObject>())) }))
            .put("monitored_groups", JSONArray(if (service == org.openmcx.client.body.McService.MCPTT) client.monitoredGroups else emptyList()))
            .put("monitorable_groups", JSONArray(if (service == org.openmcx.client.body.McService.MCPTT) client.monitorableGroups else emptyList()))
            .put("wanted_groups", JSONArray(client.wantedGroups(service)))
            .put("affiliations", JSONObject(when (service) {
                org.openmcx.client.body.McService.MCVIDEO -> client.status.value.mcvideo.affiliations
                else -> client.status.value.mcptt.affiliations }))
    }

    private suspend fun functionalAlias(args: List<String>, service: org.openmcx.client.body.McService): Any {
        val client = Engine.client ?: throw IllegalStateException("not started")
        val action = args.firstOrNull() ?: throw IllegalArgumentException("usage: activate|takeover|deactivate <alias>... | use <alias>|none")
        if (action == "use") client.useAlias(args.getOrNull(1)?.takeIf { it != "none" }, service)
        else {
            // §9A.2.1.2 (TS 24.282 §22.2.1.2, TS 24.281 §20.2.1.2): not an alias a met location criterion holds and locks.
            client.userAliasRequest(action, args.drop(1), service)
        }
        return aliasJson(service)
    }

    private fun serviceOf(name: String?) = when (name ?: "mcptt") {
        "mcptt" -> org.openmcx.client.body.McService.MCPTT
        "mcdata" -> org.openmcx.client.body.McService.MCDATA
        "mcvideo", "video" -> org.openmcx.client.body.McService.MCVIDEO
        else -> throw IllegalArgumentException("service: mcptt, mcdata or mcvideo")
    }

    private fun affiliationsOf(service: org.openmcx.client.body.McService) = Engine.client!!.status.value.let {
        when (service) {
            org.openmcx.client.body.McService.MCPTT -> it.mcptt
            org.openmcx.client.body.McService.MCDATA -> it.mcdata
            org.openmcx.client.body.McService.MCVIDEO -> it.mcvideo
        }.affiliations
    }

    private fun locationRulesJson(): JSONObject {
        val rules = Engine.client?.locationRules ?: return JSONObject()
        val out = JSONObject().put("position", rules.position?.let { JSONObject().put("lat", it.lat).put("lon", it.lon) } ?: JSONObject.NULL)
        for ((service, v) in rules.state.value) out.put(service.name.lowercase(), JSONObject().put("loaded", v.loaded)
            .put("functional_aliases", JSONArray(v.aliases)).put("affiliation_rules", v.rules).put("locked", JSONArray(v.locked.toList()))
            .put("aliases_by_location", JSONArray(v.aliasesByLocation.toList())).put("rule_affiliated", JSONArray(v.ruleAffiliated.toList()))
            .put("area_left", JSONArray(v.areaLeft.toList())).put("group_areas", JSONArray(v.groupAreas.toList()))
            .put("notes", JSONArray(v.notes)).put("error", v.error ?: JSONObject.NULL)
            .put("affiliations", JSONObject(affiliationsOf(service)))
            .put("active_aliases", JSONArray(Engine.client!!.aliasesOf(service).value.active.toList())))
        return out
    }

    private fun sealJson(): JSONObject {
        val s = Engine.client?.seal?.state?.value ?: return JSONObject()
        return JSONObject().put("started", s.started).put("offline", s.offline).put("periodic", s.periodic)
            .put("minimum_interval", s.minimumInterval).put("reports_sent", s.reportsSent).put("stored", s.stored)
            .put("stored_total", s.storedTotal).put("history_sent", s.historySent).put("last_status", s.lastStatus)
            .put("report_uri", s.reportUri).put("last_error", s.lastError ?: JSONObject.NULL)
    }

    private fun aliasJson(service: org.openmcx.client.body.McService = org.openmcx.client.body.McService.MCPTT): JSONObject {
        val a = Engine.client?.aliasesOf(service)?.value ?: return JSONObject()
        return JSONObject().put("available", JSONArray(a.available)).put("active", JSONArray(a.active.toList()))
            .put("take_over_possible", JSONArray(a.takeOverPossible.toList())).put("in_use", a.inUse ?: JSONObject.NULL)
            .put("subscribed", a.subscribed).put("last_action", a.lastAction ?: JSONObject.NULL)
            .put("last_status", a.lastStatus ?: JSONObject.NULL).put("last_warning", a.lastWarning ?: JSONObject.NULL)
            .put("last_outcomes", JSONObject(a.lastOutcomes))
    }

    private suspend fun call(start: suspend (McpttService) -> Call): Any = callJson(start(mcptt()))

    /**
     * Talk [wav] (a path on the device) in the active call: request the floor, send the file
     * for at most [seconds], release. Returns once the floor is released.
     */
    private suspend fun ptt(wav: String, seconds: Double): Any {
        val service = mcptt()
        val call = service.active ?: throw IllegalStateException("no call")
        val media = call.media ?: throw IllegalStateException("no media")
        val file = java.io.File(wav)
        if (!file.canRead()) throw IllegalArgumentException("cannot read $wav")
        Engine.fileAudio?.nextSource = file
        service.pttPress(call)
        val granted = withTimeoutOrNull(5_000) { media.floor.state.first { it == FloorState.HAS_PERMISSION } }
        if (granted == null) {
            Engine.fileAudio?.nextSource = null
            service.pttRelease(call)
            return JSONObject().put("granted", false).put("floor", call.lastFloorEvent)
        }
        withTimeoutOrNull((seconds * 1000).toLong()) { media.floor.state.first { it != FloorState.HAS_PERMISSION } }
        service.pttRelease(call)
        withTimeoutOrNull(3_000) { media.floor.state.first { it == FloorState.NO_PERMISSION } }
        val burst = media.bursts.lastOrNull { it.direction == "sent" }
        return JSONObject().put("granted", true).put("frames", burst?.payloadHashes?.size ?: 0)
    }

    /** `sds [conversation=|reply=|app=|ext-app=] [content=text|hyperlinks] <target> <text…> [--disposition none|delivery|read|delivery-read]` */
    private suspend fun sds(args: List<String>, group: Boolean, toAlias: Boolean = false): Any {
        val service = Engine.mcdata ?: throw IllegalStateException("MCData not provisioned")
        val words = args.toMutableList()
        var disposition: DispositionRequest? = null
        val flag = words.indexOf("--disposition")
        if (flag >= 0) {
            disposition = when (words.getOrNull(flag + 1)) {
                "delivery" -> DispositionRequest.DELIVERY; "read" -> DispositionRequest.READ
                "delivery-read" -> DispositionRequest.DELIVERY_AND_READ; else -> null
            }
            words.subList(flag, minOf(flag + 2, words.size)).clear()
        }
        val ids = McdataCommands.messageIds(words)
        val content = contentType(words)
        val sent = service.send(words.first(), words.drop(1).joinToString(" "), group, disposition, ids.conversation(), ids.inReplyTo,
            toAlias = toAlias, payloadType = content, applicationId = ids.applicationId, extendedApplicationId = ids.extendedApplicationId)
        Engine.sent(sent)
        return JSONObject().put("message_id", sent.messageId.toString()).put("status", sent.status).put("dppk_id", sent.dppkId ?: JSONObject.NULL).put("plane", sent.plane)
    }

    /** The MCVideo group calls and alerts go to unless another is named. */
    private fun videoGroup(): String = mcvideo().groupSelection.selected ?: throw IllegalStateException("no MCVideo group")

    private fun videoSelectionJson(): JSONObject {
        val s = mcvideo().groupSelection.state.value
        fun record(r: org.openmcx.client.mcptt.ServiceRecord?): Any = r?.let { JSONObject().put("type", it.type).put("peer", it.peer)
            .put("target", it.target ?: JSONObject.NULL).put("outcome", it.outcome ?: JSONObject.NULL).put("at", it.at) } ?: JSONObject.NULL
        return JSONObject().put("selected_group", mcvideo().groupSelection.selected ?: JSONObject.NULL).put("handled", record(s.handled))
            .put("outcome", record(s.outcome)).put("last_request", s.lastRequest?.let(::resultJson) ?: JSONObject.NULL)
    }

    private fun mcpttPreJson(p: org.openmcx.client.mcptt.McpttPreSessionStatus): JSONObject = JSONObject().put("state", p.state)
        .put("uri", p.uri ?: JSONObject.NULL).put("call_id", p.callId ?: JSONObject.NULL).put("control", p.control)
        .put("implicit", p.implicit).put("call", p.callIdOver ?: JSONObject.NULL).put("calls", p.calls)
        .put("last_control", p.lastControl ?: JSONObject.NULL).put("floor_priority", p.floorPriority ?: JSONObject.NULL)
        .put("refreshes", p.refreshes).put("modified", p.modified).put("resumed", p.resumed).put("reestablished", p.reestablished)
        .put("error", p.error ?: JSONObject.NULL).put("release_reason", p.releaseReason ?: JSONObject.NULL)
        .put("audio_port", p.audioPort ?: JSONObject.NULL).put("floor_port", p.floorPort ?: JSONObject.NULL)
        .put("ice", p.ice).put("ice_needs_updated_offer", p.iceNeedsUpdatedOffer).put("ice_selected", p.iceSelected ?: JSONObject.NULL)
        .put("ice_restarts", p.iceRestarts)
        .put("usable", Engine.mcptt?.preSession?.usable == true).put("wanted", Engine.mcptt?.preSession?.wanted == true)

    private fun videoPreJson(p: org.openmcx.client.mcvideo.McvideoPreSessionStatus): JSONObject = JSONObject().put("state", p.state)
        .put("uri", p.uri ?: JSONObject.NULL).put("call_id", p.callId ?: JSONObject.NULL).put("call", p.call ?: JSONObject.NULL)
        .put("calls", p.calls).put("refreshes", p.refreshes).put("modified", p.modified).put("resumed", p.resumed)
        .put("reestablished", p.reestablished).put("error", p.error ?: JSONObject.NULL).put("release_reason", p.releaseReason ?: JSONObject.NULL)
        .put("usable", Engine.mcvideo?.preSession?.usable == true).put("wanted", Engine.mcvideo?.preSession?.wanted == true)

    private fun preJson(p: org.openmcx.client.mcdata.PreSessionStatus): JSONObject = JSONObject().put("state", p.state)
        .put("uri", p.uri ?: JSONObject.NULL).put("call_id", p.callId ?: JSONObject.NULL)
        .put("communication", p.communication ?: JSONObject.NULL).put("communication_uri", p.communicationUri ?: JSONObject.NULL)
        .put("communication_id", p.communicationId ?: JSONObject.NULL).put("last_state", p.lastState ?: JSONObject.NULL)
        .put("established", p.established).put("terminated", p.terminated).put("setup", p.setup ?: JSONObject.NULL)
        .put("session_expires", p.sessionExpires).put("refreshes", p.refreshes).put("resumed", p.resumed)
        .put("reestablished", p.reestablished).put("error", p.error ?: JSONObject.NULL)
        .put("release_reason", p.releaseReason ?: JSONObject.NULL).put("usable", Engine.mcdataMedia?.preSession?.usable == true)
        .put("wanted", Engine.mcdataMedia?.preSession?.wanted == true)

    private fun media(): org.openmcx.client.mcdata.McdataMediaService = Engine.mcdataMedia ?: throw IllegalStateException("MCData not provisioned")

    /** An MCData ID, or a group as group=<group>: (target, is a group). */
    private fun mediaTarget(word: String) = if (word.startsWith("group=")) word.removePrefix("group=") to true else word to false

    private fun disposition(word: String?) = when (word) {
        "delivery" -> DispositionRequest.DELIVERY; "read" -> DispositionRequest.READ
        "delivery-read", "both" -> DispositionRequest.DELIVERY_AND_READ; else -> null
    }

    private suspend fun sdsMedia(args: List<String>): Any {
        val words = args.toMutableList()
        val flag = words.indexOf("--disposition")
        val disposition = if (flag >= 0) disposition(words.getOrNull(flag + 1)).also { words.subList(flag, minOf(flag + 2, words.size)).clear() } else null
        val ids = McdataCommands.messageIds(words)
        val content = contentType(words)
        val (target, group) = mediaTarget(words.first())
        val sent = media().sendStandalone(target, words.drop(1).joinToString(" "), group, disposition, ids.conversation(), ids.inReplyTo,
            payloadType = content, applicationId = ids.applicationId, extendedApplicationId = ids.extendedApplicationId)
        Engine.sent(sent)
        return JSONObject().put("message_id", sent.messageId.toString()).put("status", sent.status).put("plane", sent.plane)
            .put("communication", media().communications.value.lastOrNull()?.let(::mediaJson))
    }

    private suspend fun sdsSession(args: List<String>): Any = when (args.firstOrNull()) {
        "send" -> {
            val words = args.drop(1).toMutableList()
            val ids = McdataCommands.messageIds(words)
            val d = disposition(words.firstOrNull())
            val text = words.drop(if (d != null) 1 else 0).joinToString(" ")
            require(text.isNotBlank()) { "sds-session send [conversation=|reply=|app=|ext-app=] [delivery|read|both] <text>" }
            val sent = media().sessionSend(text, d, ids = ids)
            Engine.sent(sent)
            JSONObject().put("message_id", sent.messageId.toString())
        }
        "close" -> {
            // TS 24.282 §13.2.2.2.4.3 step 3A: "close all" asks for the end of the communication for every participant.
            media().close(reason = if (args.getOrNull(1) == "all") "SIP;cause=200;text=\"User requested release\"" else null)
            "released"
        }
        "rejoin" -> mediaJson(media().rejoinAdhoc())
        null -> media().session?.let(::mediaJson) ?: JSONObject.NULL
        else -> {
            val (target, group) = mediaTarget(args[0])
            val priority = when { "emergency" in args -> "emergency"; "imminent" in args -> "imminent"; else -> "normal" }
            mediaJson(media().openSession(target, group, priority, alert = "alert" in args))
        }
    }

    private suspend fun fdMedia(words: List<String>): Any {
        val args = words.toMutableList()
        val ids = McdataCommands.messageIds(args)
        val (target, group) = mediaTarget(args[0])
        val source = java.io.File(args[1])
        if (!source.canRead()) throw IllegalArgumentException("cannot read ${args[1]}")
        fun option(name: String) = args.firstOrNull { it.startsWith("$name=") }?.removePrefix("$name=")
        val name = option("name") ?: source.name
        val priority = when { "emergency" in args -> "emergency"; "imminent" in args -> "imminent"; else -> "normal" }
        return mediaJson(media().sendFile(target, group, name, source.readBytes(), option("type") ?: AttachmentFiles.mediaType(null, name),
            mandatory = "mandatory" in args, completion = "completed" in args, priority = priority, ids = ids))
    }

    private fun mediaJson(c: org.openmcx.client.mcdata.MediaCommunication): JSONObject = JSONObject()
        .put("id", c.id).put("kind", c.kind).put("outgoing", c.outgoing).put("peer", c.peer).put("group", c.group)
        .put("state", c.state).put("status", c.status).put("warning", c.warning).put("error", c.error)
        .put("emergency", c.emergency).put("imminent_peril", c.imminentPeril).put("message_id", c.messageId?.toString())
        .put("adhoc", c.adhoc).put("sender_alias", c.senderAlias).put("called_alias", c.calledAlias)
        .put("key_group", c.securityGroup).put("protected", c.keyId != null).put("dppk_id", c.keyId ?: JSONObject.NULL)
        .put("conversation_id", c.conversationId.toString()).put("security", c.security).put("release", c.release)
        .put("msrp_role", c.msrpRole)
        .put("file", c.fileName).put("size", c.fileSize).put("sha256", c.sha256).put("path", c.filePath)
        .put("transferred_size", c.transferredSize).put("transferred_sha256", c.transferredSha256)
        .put("messages", JSONArray(c.messages.map { it.take(120) })).put("pre_established", c.preEstablished)
        .put("session_identity", c.sessionIdentity)
        .put("resource_priority", c.resourcePriority)
        .put("priority_states", Engine.mcdataMedia?.priority?.states?.let { JSONObject(it.names()) })
        .put("application_id", c.applicationId).put("extended_application_id", c.extendedApplicationId?.data)

    private fun mcvideo(): McvideoService = Engine.mcvideo ?: throw IllegalStateException("MCVideo not provisioned")

    /** Hold Transmit for [seconds]: request, wait for the grant, send, release; returns the counters. */
    private suspend fun videoTransmit(seconds: Double): Any {
        val service = mcvideo()
        val call = service.active ?: throw IllegalStateException("no video call")
        val media = call.media ?: throw IllegalStateException("no media")
        val before = media.stats.picturesSent.get()
        service.transmit(call)
        // Decided either way: granted, or rejected back to no permission.
        val granted = withTimeoutOrNull(5_000) { media.control.state.first { it != TxState.PENDING_REQUEST } } == TxState.HAS_PERMISSION
        if (!granted) { service.stopTransmit(call); return JSONObject().put("granted", false).put("events", JSONArray(call.events)) }
        kotlinx.coroutines.delay((seconds * 1000).toLong())
        service.stopTransmit(call)
        withTimeoutOrNull(3_000) { media.control.state.first { it == TxState.NO_PERMISSION } }
        return JSONObject().put("granted", true).put("pictures", media.stats.picturesSent.get() - before)
            .put("audio", media.stats.audioSent.get())
    }

    /** Record [seconds] from the microphone with an audio [source] (voice, mic, recognition, camcorder) and report its level. */
    @android.annotation.SuppressLint("MissingPermission")
    private fun micTest(source: String, seconds: Double, ns: Boolean): JSONObject {
        val src = when (source) {
            "mic" -> android.media.MediaRecorder.AudioSource.MIC
            "recognition" -> android.media.MediaRecorder.AudioSource.VOICE_RECOGNITION
            "camcorder" -> android.media.MediaRecorder.AudioSource.CAMCORDER
            else -> android.media.MediaRecorder.AudioSource.VOICE_COMMUNICATION
        }
        val rate = 16000
        val record = android.media.AudioRecord(src, rate, android.media.AudioFormat.CHANNEL_IN_MONO, android.media.AudioFormat.ENCODING_PCM_16BIT,
            maxOf(android.media.AudioRecord.getMinBufferSize(rate, android.media.AudioFormat.CHANNEL_IN_MONO, android.media.AudioFormat.ENCODING_PCM_16BIT), 6400))
        val suppressor = if (ns && android.media.audiofx.NoiseSuppressor.isAvailable()) android.media.audiofx.NoiseSuppressor.create(record.audioSessionId) else null
        val buf = ShortArray((rate * seconds).toInt())
        record.startRecording()
        var filled = 0
        while (filled < buf.size) { val n = record.read(buf, filled, buf.size - filled); if (n <= 0) break; filled += n }
        record.stop(); suppressor?.release(); record.release()
        var sum = 0.0; var peak = 0
        for (i in 0 until filled) { sum += buf[i].toDouble() * buf[i]; peak = maxOf(peak, kotlin.math.abs(buf[i].toInt())) }
        return JSONObject().put("source", source).put("ns", suppressor != null).put("samples", filled)
            .put("rms", kotlin.math.sqrt(sum / maxOf(1, filled)).toInt()).put("peak", peak)
    }

    /** What the platform does with call audio: mode, the device it goes to, and the voice call volume. */
    private fun audioState(): JSONObject {
        val am = context.getSystemService(android.media.AudioManager::class.java)
        val device = if (android.os.Build.VERSION.SDK_INT >= 31) am.communicationDevice?.let { "${it.type}:${it.productName}" } else null
        return JSONObject().put("mode", am.mode).put("communication_device", device)
            .put("speakerphone", @Suppress("DEPRECATION") am.isSpeakerphoneOn)
            .put("voice_volume", am.getStreamVolume(android.media.AudioManager.STREAM_VOICE_CALL))
            .put("voice_volume_max", am.getStreamMaxVolume(android.media.AudioManager.STREAM_VOICE_CALL))
    }

    /** The ad hoc group of this user's own MCPTT ad hoc group emergency alert, else of the one received alert. */
    private fun adhocAlertGroup(): String {
        val mcptt = Engine.alertHandlers.firstOrNull { it.service == org.openmcx.client.location.LocationService.MCPTT }
        mcptt?.adhoc?.value?.group?.let { return it }
        val received = Engine.alerts?.received().orEmpty().filter { it.adhoc && org.openmcx.client.location.LocationService.MCPTT in it.services }
            .mapNotNull { it.group }.distinct()
        return received.singleOrNull() ?: throw IllegalStateException(if (received.isEmpty()) "no ad hoc emergency alert group known"
            else "several ad hoc alerts: name the ad hoc group")
    }

    private fun alertState(): JSONObject {
        val center = Engine.alerts ?: return JSONObject()
        return JSONObject()
            .put("own", JSONObject(center.own().entries.associate { (s, g) -> s.lower to JSONArray(g.toList()) }))
            .put("adhoc", JSONObject(Engine.alertHandlers.mapNotNull { h -> h.adhoc.value?.let { h.service.lower to JSONObject().put("group", it.group).put("criteria", it.criteria) } }.toMap()))
            .put("received", JSONArray(center.received().map { a ->
                JSONObject().put("person", a.person).put("services", JSONArray(a.services.map { it.lower })).put("group", a.group)
                    .put("adhoc", a.adhoc).put("criteria", a.criteria).put("lat", a.latitude).put("lon", a.longitude)
            }))
            .put("notices", JSONArray(Engine.alertHandlers.flatMap { h -> h.notices.map { n ->
                JSONObject().put("service", n.service.lower).put("alert_area", n.alertArea).put("entered", n.entered).put("group", n.group).put("alerted", n.alerted).put("affiliation", n.affiliation).put("at", n.at)
            } }))
            .put("result", Engine.alertResult.value)
            // TS 24.379 annex G.5 (TS 24.282 annex G.4 MDEA): this user's alert state on each group it is not "1: no-alert"
            // on, by service; G.1: the emergency state the service's own alerts and calls set.
            .put("mea", JSONObject(Engine.alertHandlers.filter { it.service != org.openmcx.client.location.LocationService.MCVIDEO }.associate { h ->
                h.service.lower to JSONObject(h.groupStore.all.value.filterValues { it.states.mea != org.openmcx.client.mcptt.Mea.NO_ALERT }
                    .mapValues { it.value.states.mea.text }) }))
            .put("emergency_state", JSONObject(Engine.alertHandlers.filter { it.service != org.openmcx.client.location.LocationService.MCVIDEO }
                .associate { h -> h.service.lower to h.inEmergencyState() }))
            // TS 24.379 annex G.20: the MCPTT ad hoc group emergency alert state ("AH-MEA 3: adhoc-emergency-alert-initiated").
            .put("adhoc_alert_state", Engine.alertHandlers.firstOrNull { it.service == org.openmcx.client.location.LocationService.MCPTT }
                ?.adhocAlertState?.value?.text ?: JSONObject.NULL)
            // TS 24.282 annex G.4.13: the MCData one.
            .put("mcdata_adhoc_alert_state", Engine.alertHandlers.firstOrNull { it.service == org.openmcx.client.location.LocationService.MCDATA }
                ?.adhocAlertState?.value?.text ?: JSONObject.NULL)
            // TS 24.281 annex G: MCVideo's emergency state, ad hoc alert state (AH-MEA) and group states (MVEG ... MVEA).
            .put("video", Engine.alertHandlers.firstOrNull { it.service == org.openmcx.client.location.LocationService.MCVIDEO }?.let { h ->
                JSONObject().put("emergency_state", h.inEmergencyState()).put("adhoc_alert_state", h.adhocAlertState.value.text)
                    .put("groups", JSONObject(h.groupStore.all.value.mapValues { (_, g) -> videoStates(g.states.names()) }))
            } ?: JSONObject.NULL)
            .put("events", JSONArray(Engine.alertHandlers.flatMap { h -> h.events.toList() }))
    }

    /** Annex G states under their TS 24.281 names: {"mveg": "MVEG 2: in-progress", ...}. */
    private fun videoStates(names: Map<String, String>) = JSONObject(names.entries.associate { (k, v) ->
        k.replaceFirst("m", "mv") to org.openmcx.client.mcvideo.McvideoPriority.names(v) })

    private fun videoJson(call: VideoCall): JSONObject {
        val media = call.media
        return JSONObject().put("id", call.id).put("peer", call.peer).put("group", call.groupId).put("session_type", call.sessionType)
            .put("calling_alias", call.callingAlias).put("called_alias", call.calledAlias)
            .put("outgoing", call.outgoing).put("state", call.state).put("pre_established", call.preEstablished)
            .put("priority", call.priority).put("push_url", call.pushUrl)
            .put("protected", call.media?.local?.protected == true).put("pck_id", call.pckId)
            .put("control_protected", call.media?.protection?.protectsControl == true)
            .put("gmk_id", (call.media?.protection as? org.openmcx.client.mcvideo.CallProtection.Group)?.gmkId)
            .put("gmk_ids", (call.media?.protection as? org.openmcx.client.mcvideo.CallProtection.Group)?.gmkIds?.let { JSONArray(it) })
            .put("protection_failures", call.media?.protection?.failures)
            .put("security_group", call.securityGroup)
            .put("ambient_type", call.ambientType).put("ambient_role", call.ambientRole).put("may_release", call.mayRelease)
            .put("hidden", call.hidden)
            .put("states", if (call.isAdhoc) videoStates(call.adhocStates.names()) else if (call.sessionType == "private") videoStates(call.privateStates.names())
                else call.groupId?.let { videoStates(mcvideo().groupStore.of(it).names()) })
            .put("reason", call.releaseReason).put("transmission_control", call.transmissionControl)
            .put("transmission", media?.takeIf { it.isStarted }?.control?.state?.value?.name)
            .put("transmitter", media?.takeIf { it.isStarted }?.control?.transmitter)
            .put("receiving", media?.takeIf { it.isStarted }?.control?.receiving)
            .put("reception", media?.takeIf { it.isStarted }?.control?.reception?.value?.name)
            .put("queue_position", media?.takeIf { it.isStarted }?.control?.queuePosition)
            .put("timeouts", JSONArray(media?.takeIf { it.isStarted }?.control?.timeouts ?: emptyList<String>()))
            .put("granted_by_sdp", call.grantedBySdp)
            .put("kms_uri", call.kmsUri).put("kms_source", call.kmsSource)
            .put("krr", call.krr?.let { JSONObject().put("creator", it.creator).put("receiver_kms", it.receiverKms).put("receiver_list", JSONArray(it.receiverList)) })
            .put("request_priority", media?.takeIf { it.isStarted }?.control?.priority)
            .put("request_reception_priority", media?.takeIf { it.isStarted }?.control?.receptionPriority)
            .put("negotiated_priority", call.negotiatedPriority).put("negotiated_reception_priority", call.negotiatedReceptionPriority)
            .put("events", JSONArray(call.events)).put("participants", JSONObject(call.participants))
            .put("pictures_sent", media?.stats?.picturesSent?.get()).put("pictures_received", media?.stats?.picturesReceived?.get())
            .put("undecoded", media?.stats?.undecoded?.get()).put("skipped_before_key", media?.stats?.skippedBeforeKey?.get())
            .put("lost", media?.stats?.lost).put("audio_sent", media?.stats?.audioSent?.get()).put("audio_received", media?.stats?.audioReceived?.get())
            .put("rtp_discarded", media?.stats?.rtpDiscarded?.get())
    }

    private fun fd(): FdService = Engine.fd ?: throw IllegalStateException("MCData not provisioned")

    /** `content=text|hyperlinks` taken off [words]: the payload content type (TS 24.282 table 15.2.13-2). */
    private fun contentType(words: MutableList<String>): Int {
        if (words.firstOrNull()?.startsWith("content=") != true) return org.openmcx.client.mcdata.PayloadType.TEXT
        return when (words.removeAt(0).removePrefix("content=")) {
            "text" -> org.openmcx.client.mcdata.PayloadType.TEXT
            "hyperlinks" -> org.openmcx.client.mcdata.PayloadType.HYPERLINKS
            else -> throw IllegalArgumentException("content= is text or hyperlinks")
        }
    }

    /** `fd-send [conversation=|reply=|app=|ext-app=] [description=] <target> <path on the device> [name] [type]`: stage the file as the picker would, then send it. */
    private suspend fun fdSend(words: List<String>, group: Boolean): Any {
        val service = fd()
        val args = words.toMutableList()
        val ids = McdataCommands.messageIds(args)
        // TS 24.282 §15.2.17: the file-description
        val description = args[0].takeIf { it.startsWith("description=") }?.also { args.removeAt(0) }?.removePrefix("description=")
        val source = java.io.File(args[1])
        if (!source.canRead()) throw IllegalArgumentException("cannot read ${args[1]}")
        val name = args.getOrNull(2) ?: source.name
        val limit = Engine.client!!.config.mcdata!!.fd.let { FdPolicy.effectiveLimit(it.copy(userMaxBytes = null), null) }
        val (file, metadata) = source.inputStream().use {
            AttachmentFiles.stage(AttachmentFiles.stagingDirectory(context), name,
                args.getOrNull(3) ?: AttachmentFiles.mediaType(null, name), source.length(), it, limit)
        }
        return fdJson(service.send(args[0], group, file,
            metadata.copy(modified = source.lastModified() / 1000, description = description), ids))
    }

    private fun fdJson(r: FdRecord): JSONObject = JSONObject()
        .put("id", r.id).put("conversation_id", r.conversationId).put("direction", r.direction.name.lowercase())
        .put("peer", r.peer).put("group", r.group).put("name", r.metadata.name).put("type", r.metadata.mediaType)
        .put("size", r.metadata.size).put("sha256", r.metadata.sha256).put("url", r.url).put("state", r.state.name.lowercase())
        .put("transferred", r.transferred).put("error", r.error).put("mandatory", r.mandatory)
        .put("notifications", JSONObject(r.notifications.mapValues { it.value.name.lowercase() }))
        .put("notification_log", JSONArray(r.notificationLog.map { JSONObject().put("from", it.from).put("type", it.type.name.lowercase()) }))
        .put("openable", AttachmentFiles.openable(r) != null).put("release", r.release)
        .put("available_until", r.metadata.availableUntil).put("modified", r.metadata.modified).put("description", r.metadata.description)
        .put("release_reason", r.releaseReason).put("in_reply_to", r.inReplyTo)
        .put("application_id", r.applicationId).put("extended_application_id", r.extendedApplicationId?.data)

    private fun annexG(call: Call): Any {
        val service = Engine.mcptt ?: return JSONObject.NULL
        val group = call.groupId?.takeIf { call.type == org.openmcx.client.mcptt.CallType.PREARRANGED || call.type == org.openmcx.client.mcptt.CallType.CHAT }
        if (call.type == org.openmcx.client.mcptt.CallType.PRIVATE) return JSONObject(call.privateStates.names())
        if (call.type == org.openmcx.client.mcptt.CallType.ADHOC) return JSONObject(call.adhocStates.names())
        return group?.let { JSONObject(service.groupStore.of(it).names()) } ?: JSONObject.NULL
    }

    private fun callJson(call: Call): JSONObject = JSONObject()
        .put("id", call.id).put("pre_established", call.preEstablished).put("session_uri", call.sessionUri).put("type", call.type.sessionType).put("outgoing", call.outgoing)
        .put("peer", call.peer).put("group", call.groupId).put("state", call.state).put("reason", call.releaseReason)
        .put("floor", call.media?.let { if (it.isStarted) it.floor.state.value.name else null })
        .put("floor_control", call.floorControl).put("muted", call.media?.muted == true).put("priority", call.priority)
        // TS 24.379 annex G: the priority states of the call's group (G.3 to G.8), of the private call (G.10 to G.12) or
        // of the ad hoc call (G.15, G.16, G.18, G.19).
        .put("annex_g", annexG(call))
        .put("calling_alias", call.callingAlias).put("called_alias", call.calledAlias)
        .put("talker", call.media?.let { if (it.isStarted) it.floor.talker else null })
        .put("queue_position", call.media?.takeIf { it.isStarted }?.floor?.queuePosition?.value)
        .put("pending_floor_confirmation", call.media?.takeIf { it.isStarted }?.floor?.offered?.value == true)
        .put("floor_events", JSONArray(call.floorEvents))
        .put("implicit_floor_request", call.implicitFloorRequest ?: JSONObject.NULL).put("granted_offered", call.grantedOffered)
        .put("first_to_answer", call.firstToAnswer).put("invitees", JSONArray(call.invitees)).put("broadcast", call.broadcast)
        .put("criteria", call.criteria ?: JSONObject.NULL).put("associated_group", call.associatedGroup ?: JSONObject.NULL)
        .put("floor_priority", call.floorPriority ?: JSONObject.NULL).put("session_uri", call.sessionUri ?: JSONObject.NULL)
        .put("last_modification", call.lastModification ?: JSONObject.NULL)
        .put("ambient_type", call.ambientType ?: JSONObject.NULL).put("ambient_role", call.ambientRole ?: JSONObject.NULL)
        .put("hidden", call.hidden).put("may_release", call.mayRelease).put("service", call.service ?: JSONObject.NULL)
        .put("answer_mode", call.answerMode ?: JSONObject.NULL).put("forwarding_sequence", call.forwardingSequence)
        // RFC 5359 §2.1: put on hold by this user (an announced transfer, TS 24.379 §11.1.8.2.3 1)).
        .put("held", call.held)
        // TS 24.379 §10.1.3.2: the conference event subscription and the participants its notifications list.
        .put("conference", JSONObject().put("subscribed", call.conferenceSubscribed).put("version", call.conferenceVersion ?: JSONObject.NULL)
            .put("notifications", call.conferenceNotifications).put("participants", JSONObject(call.participants))
            .put("participant_aliases", JSONObject(call.participantAliases)))
        // TS 24.379 §6.3.3.3: an acknowledged group call that went ahead without all required members (warning 111) or
        // was abandoned (112), the <non-acknowledged-user> list of the SIP INFO and the in-dialog notices.
        .put("acknowledged_call", if (call.acknowledgement == null && call.nonAcknowledgedUsers.isEmpty() && call.acknowledgementNotices == 0) JSONObject.NULL
            else JSONObject().put("outcome", call.acknowledgement ?: JSONObject.NULL)
                .put("proceeded_without_required", call.acknowledgement == "proceeded-without-required")
                .put("non_acknowledged_users", JSONArray(call.nonAcknowledgedUsers)).put("notices", call.acknowledgementNotices))
        // TS 33.180 §7.3 with TS 24.379 §17.1: the speech protection, and an ad hoc call's preconfigured group.
        .put("protected", call.media?.local?.protected == true).put("security_group", call.securityGroup ?: JSONObject.NULL)
        .put("pck_id", call.offeredPckId ?: JSONObject.NULL)
        .put("gmk_id", (call.media?.protection as? org.openmcx.client.mcvideo.CallProtection.Group)?.gmkId ?: JSONObject.NULL)
        // TS 33.180 §5.7.1: the GMKs the call holds (several after a key change during it).
        .put("gmk_ids", (call.media?.protection as? org.openmcx.client.mcvideo.CallProtection.Group)?.gmkIds?.let { JSONArray(it) } ?: JSONObject.NULL)
        .put("protection_failures", call.media?.protection?.failures ?: JSONObject.NULL)
        .put("bursts", JSONArray(call.media?.bursts?.map { b ->
            JSONObject().put("direction", b.direction).put("ssrc", b.ssrc).put("frames", b.payloadHashes.size)
                .put("hashes", JSONArray(b.payloadHashes)).put("started_at", b.startedAt)
                .put("requested_at", b.requestedAt).put("granted_at", b.grantedAt)
                .put("first_playout_at", b.firstPlayoutAt).put("concealed", b.concealed).put("late", b.late)
        } ?: emptyList<JSONObject>()))

    /** The call-back requests sent and received, the requests carried out and the outcomes of this user's own. */
    private fun callServicesJson(): JSONObject {
        val st = Engine.mcptt?.services?.state?.value ?: return JSONObject()
        fun record(r: org.openmcx.client.mcptt.ServiceRecord) = JSONObject().put("type", r.type).put("peer", r.peer)
            .put("target", r.target ?: JSONObject.NULL).put("outcome", r.outcome ?: JSONObject.NULL).put("notify", r.notify).put("at", r.at)
        return JSONObject().put("callbacks_sent", JSONObject(st.callBacksSent))
            .put("callbacks_received", JSONObject(st.callBacksReceived.mapValues { (_, r) ->
                JSONObject().put("urgency", r.urgency).put("time", r.time ?: JSONObject.NULL) }))
            .put("handled", JSONArray(st.handled.map(::record))).put("outcomes", JSONArray(st.outcomes.map(::record)))
            .put("last_request", st.lastRequest?.let(::resultJson) ?: JSONObject.NULL)
            .put("selected_group", Engine.selectedGroup.value ?: JSONObject.NULL)
            .put("alert_cancel_pending", JSONArray(Engine.alertHandlers.firstOrNull { it.service == org.openmcx.client.location.LocationService.MCPTT }
                ?.alertCancelPending().orEmpty().toList()))
            .put("announced_transfer", st.announced?.let { a -> JSONObject().put("transferred", a.transferred).put("target", a.target)
                .put("state", a.state).put("replaces", a.replaces ?: JSONObject.NULL).put("existing", a.existing) } ?: JSONObject.NULL)
            .put("group_states", JSONObject(Engine.alertHandlers.firstOrNull { it.service == org.openmcx.client.location.LocationService.MCPTT }?.groupStates?.value?.mapValues { (_, g) ->
                JSONObject().put("emergency", g.emergency).put("imminent_peril", g.imminentPeril).put("by", g.by ?: JSONObject.NULL)
                    // TS 24.379 annex G.3, G.4, G.7, G.8: the group's states by their names ("MEG 2: in-progress").
                    .put("meg", g.states.meg.text).put("megc", g.states.megc.text).put("mig", g.states.mig.text).put("migc", g.states.migc.text)
                    .put("mea", g.states.mea.text)
            } ?: emptyMap<String, JSONObject>()))
    }

    private fun status(): JSONObject {
        val network = NetworkStatus.current.value?.json() ?: JSONObject.NULL
        val access = org.openmcx.client.app.security.AccessDecision.json(Engine.client?.imsAka)
        val client = Engine.client ?: return JSONObject().put("phase", "not-started").put("network", network).put("sip_access", access)
        val s = client.status.value
        fun service(state: org.openmcx.client.client.ServiceState) =
            JSONObject().put("authorised", state.authorised).put("affiliations", JSONObject(state.affiliations))
                .put("refused", state.refused ?: JSONObject.NULL).put("next_retry_at", state.nextRetryAt ?: JSONObject.NULL)
                .put("by_register", state.byRegister)
        return JSONObject().put("phase", s.phase).put("registered", s.registered).put("limited_service", s.limitedService)
            .put("user", client.config.sip.publicUserId)
            .put("mcptt", service(s.mcptt)).put("mcdata", service(s.mcdata)).put("mcvideo", service(s.mcvideo))
            .put("token_expires_at", s.tokenExpiresAt).put("token_refreshes", s.tokenRefreshes).put("password_logins", s.passwordLogins)
            .put("last_error", s.lastError)
            .put("logged_off", s.loggedOff).put("log_off", JSONObject(s.logOff)).put("deregistered", s.deregistered ?: JSONObject.NULL)
            .put("offline_since", s.offlineSince ?: JSONObject.NULL).put("next_retry_at", s.nextRetryAt ?: JSONObject.NULL)
            .put("signed_out", s.signedOut ?: JSONObject.NULL)
            .put("network_deregistered", s.networkDeregistered ?: JSONObject.NULL).put("reg_subscribed", s.regSubscribed)
            .put("documents", JSONObject().put("configuration_subscription", s.configurationSubscription ?: JSONObject.NULL)
                .put("configuration_notifications", s.configurationNotifications)
                .put("group_subscription", s.groupDocumentSubscription ?: JSONObject.NULL)
                .put("group_notifications", s.groupDocumentNotifications))
            .put("flow", client.ua.flow?.connection?.let { "${it.localHost}:${it.localPort}" })
            .put("network", network).put("sip_access", access)
            .put("pid", android.os.Process.myPid())
            // The service's foreground types as the app sees them: Android 13's dumpsys does not print them.
            .put("fgs_types", (context as? android.app.Service)?.takeIf { android.os.Build.VERSION.SDK_INT >= 29 }?.foregroundServiceType ?: JSONObject.NULL)
            .put("calls", JSONArray(Engine.mcptt?.calls?.value?.map(::callJson) ?: emptyList<JSONObject>()))
            .put("functional_aliases", aliasJson())
            .put("procedures", proceduresJson())
            .put("regroups", regroupsJson())
            .put("call_services", callServicesJson())
            .put("mcdata_functional_aliases", aliasJson(org.openmcx.client.body.McService.MCDATA))
            .put("mcvideo_functional_aliases", aliasJson(org.openmcx.client.body.McService.MCVIDEO))
            .put("history", JSONArray(Engine.mcptt?.history?.map(::callJson) ?: emptyList<JSONObject>()))
            .put("inbox", JSONArray(Engine.mcdata?.inbox?.value?.map { m ->
                JSONObject().put("message_id", m.messageId.toString()).put("conversation_id", m.conversationId.toString())
                    .put("sender", m.sender).put("group", m.group).put("text", m.text)
                    .put("sender_alias", m.senderAlias).put("called_alias", m.calledAlias)
                    .put("disposition", m.disposition?.name).put("displayed", m.displayed).put("notified", m.notified?.name)
                    .put("protected", m.dppkId != null).put("dppk_id", m.dppkId ?: JSONObject.NULL).put("authenticated", m.authenticated)
                    .put("key_group", m.keyGroup).put("plane", m.plane).put("length", m.text.length)
                    .put("application_id", m.applicationId).put("extended_application_id", m.extendedApplicationId?.data)
                    .put("in_reply_to", m.inReplyTo?.toString())
                    .put("thread", m.thread?.let { JSONObject().put("new_conversation", it.newConversation).put("first", it.first.toString())
                        .put("in_reply_to_known", it.inReplyToKnown) })
                    .put("delivered_to", if (m.forApplication) "application" else "user")
            } ?: emptyList<JSONObject>()))
            .put("files", JSONArray(Engine.fd?.records?.value?.map(::fdJson) ?: emptyList<JSONObject>()))
            .put("media", JSONArray(Engine.mcdataMedia?.communications?.value?.map(::mediaJson) ?: emptyList<JSONObject>()))
            .put("pre_session", Engine.mcptt?.preSession?.status?.value?.let(::mcpttPreJson) ?: JSONObject.NULL)
            .put("mcvideo_pre_session", Engine.mcvideo?.preSession?.status?.value?.let(::videoPreJson) ?: JSONObject.NULL)
            .put("mcdata_pre_session", Engine.mcdataMedia?.preSession?.status?.value?.let(::preJson) ?: JSONObject.NULL)
            .put("mcdata_regroups", JSONObject().also { o ->
                McdataExtras.regroups?.state?.value?.regroups?.forEach { (uri, r) ->
                    o.put(uri, JSONObject().put("type", if (r.userRegroup) "user" else "group").put("preconfigured", r.preconfigured)
                        .put("groups", JSONArray(r.groups)).put("users", JSONArray(r.users)))
                } })
            .put("outbox", JSONArray(Engine.mcdata?.outbox?.value?.map { m ->
                JSONObject().put("message_id", m.messageId.toString()).put("target", m.target).put("group", m.group)
                    .put("text", m.text).put("status", m.status).put("dppk_id", m.dppkId ?: JSONObject.NULL).put("plane", m.plane)
                    .put("key_group", m.keyGroup).put("notifications", JSONObject(m.notifications.mapValues { it.value.name }))
            } ?: emptyList<JSONObject>()))
    }

    companion object {
        const val SOCKET = "mcxclient-control"
        private const val TAG = "mcx.control"
    }
}
