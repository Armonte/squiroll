update <- null;

function Check() {
    local now = ::manbow.timeGetTime();
    if (now - time_stamp < interval)return;
    time_stamp = now;

    if (::LOBBY.GetNetworkState() == ::LOBBY.CLOSED)
        ::LOBBY.Connect("","","",::config.network.lobby_name,::config.network.lobby_name);
}

function Update() {
    if (abort) {
        local reason = abort;
        abort = null;
        Stop(reason);
    }
    // Stay in the lobby between matches, never during one.
    if (!phase && !::network.inst)Check();
    if (update)update();
}

function UpdateIdle() {
    ::punch.ignore_ping();
}

// Hosting: somebody asks for a match.
function UpdatePrompt() {
    if (!::network.request)return WaitAgain();   // cancelled by the other player
    if (::setting.network.auto_accept || ::input_all.b0 == 1) {
        // Once only: the request is used up while the screen fades.
        Enter("start", UpdateIdle);
        ::network.AcceptMatch();
        return;
    }
    if (::input_all.b1 == 1) {
        ::network.RejectMatch();
        return WaitAgain();
    }
    // The other side gives up after 30 s and says so; this is for when it cannot.
    if (timeout++ > 2100)Stop(Text("expired"));
}

// In the lobby, waiting or looking.
function UpdateMatch() {
    if (::input_all.b1 == 1)return Stop();
    if (phase == "wait" && ::network.request)return Enter("prompt", UpdatePrompt);

    if (::config.network.upnp &&
        ::LOBBY.GetLobbyUserState() == ::LOBBY.NO_OPERATION &&
        (::UPnP.GetAsyncState() == 2 || upnp_timeout++ > 360)
    ) {
        ::LOBBY.SetLobbyUserState(user_state);
    }

    if (IsConnecting() == 2)return;
    else timeout = 0;

    local host = FoundMatch();
    if (host) {
        ::print("match found\n");
        local port = ::LOBBY.GetMatchUserData();
        local target = GetHost(host);
        Connect(target.ip,port.tointeger(),0);
        Enter("meet", UpdateMatchFound);
    }
}

// Connecting to the host the lobby found, then waiting for its answer.
function UpdateMatchFound() {
    if (::input_all.b1 == 1)return Stop();
    if (phase == "meet") {
        if (::network.request)return Enter("asked", UpdateMatchFound);
        if (!::network.inst && timeout++ > 360) {
            ::print("match connection fail\n");
            ::network.Terminate();
            Enter("find", UpdateMatch);
            ::LOBBY.SetLobbyUserState(user_state);
        }
        return;
    }
    if (timeout++ > 1800) {
        ::print("host is afk\n");
        ::network.HostAFK();
        SearchAgain();
    }
}

// Hosting with a code.
function UpdateRoomHost() {
    if (::input_all.b1 == 1)return Stop();
    if (::room.state() == 4)return Stop(Text(::room.error()));
    if (::network.request)return Enter("prompt", UpdatePrompt);
    // A new one when the room server went away and came back.
    local code = ::room.code();
    if (code != "" && code != room_code) {
        room_code = code;
        ::manbow.SetClipboardString(code);
    }
}

// Reaching the host of a code; from there it is like any other connection.
function UpdateRoomJoin() {
    if (::input_all.b1 == 1)return Stop();
    switch (::room.state()) {
        case 3:
            local watch = ::room.playing();
            if (!::network.StartupClient("127.0.0.1", ::room.port(), watch ? 1 : 0))
                return Stop(Text("no_socket"));
            return Enter(watch ? "watch" : "join", UpdateDirectJoin);
        case 4: return Stop(Text(::room.error()));
    }
    if (timeout++ > 2400)Stop(Text("room_link"));
}

function UpdateWaitServer() {
    if (::input_all.b1 == 1)return Stop();
    if (::network.request) {
        Enter("start", UpdateIdle);
        ::network.AcceptMatch();
    }
}

function UpdateDirectJoin() {
    // The match (or the stream, for a spectator) is starting.
    if (::network.ready || (::network.is_watch && ::network.inst))return Enter("start", UpdateIdle);
    if (::input_all.b1 == 1)return Stop();
    switch (::network.return_code) {
        case 1: return Stop(::menu.common.GetMessageText("error_busy"));
        case 2: return Stop(::menu.common.GetMessageText("error_version"));
        case 3: return Stop(::menu.common.GetMessageText("error_watch"));
        case 4: return Stop(::menu.common.GetMessageText("error_ready"));
        case 5: return Stop(Text("blocked"));
    }
    if (phase == "join" && ::network.request) {
        phase = "asked";   // connected; the host has to accept
        timeout = 0;
    }
    // 15 s without an answer, or 30 s connected without the host accepting.
    if (timeout++ > (::network.inst ? 1800 : 900))
        Stop(Text(::network.inst ? "expired" : "no_answer"));
}
