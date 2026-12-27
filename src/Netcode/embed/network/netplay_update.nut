update <- null;

function Check() {
    local now = ::manbow.timeGetTime();
    if (now - time_stamp < interval)return;
    time_stamp = now;

    if (::LOBBY.GetNetworkState() == ::LOBBY.CLOSED)
        ::LOBBY.Connect("","","",::config.network.lobby_name,::config.network.lobby_name);
}

function Update() {
    if(user_state == ::LOBBY.NO_OPERATION)Check();
    if(update)update();
}

function UpdateIdle() {
    ::punch.ignore_ping();
}

function UpdatePrompt() {
    timeout++;
    if (!::network.request) {   // cancelled by the other player
        update = UpdateMatch;
        return;
    }
    if (::setting.network.auto_accept || ::input_all.b0 == 1) {
        // Once only: the request is used up while the screen fades.
        update = UpdateIdle;
        ::network.AcceptMatch();
        return;
    }
    if (::input_all.b1 == 1) {
        ::network.RejectMatch();
        update = UpdateMatch;
    }
}

function UpdateMatch() {
    if (::network.request) {
        update = UpdatePrompt;
        return;
    }
    if (::input_all.b1 == 1)HaltInLobby();

    if (::config.network.upnp &&
        ::LOBBY.GetLobbyUserState() == ::LOBBY.NO_OPERATION &&
        (::UPnP.GetAsyncState() == 2 || upnp_timeout++ > 360)
    ) {
        ::LOBBY.SetLobbyUserState(::LOBBY.WAIT_INCOMMING);
    }

    if (IsConnecting() == 2)return;
    else timeout = 0;
   
    local host = FoundMatch();
    if (host) {
        ::LOBBY.SetLobbyUserState(::LOBBY.NO_OPERATION);
        ::print("match found\n");
        ::network.Terminate();
        local port = ::LOBBY.GetMatchUserData();
        local target = GetHost(host);
        Connect(target.ip,port.tointeger(),0);
        update = UpdateMatchFound;
    }
}

function UpdateMatchFound() {
    if (::input_all.b1 == 1) {
        if (user_state == 102)::lobby.dec_user_count();
        if (::network.request)::network.CancelRequest();
        else {
            ::LOBBY.SetLobbyUserState(::LOBBY.NO_OPERATION);
            ::network.Terminate();
            ::loop.End();
        }
        update = UpdateIdle;
        return;
    }
    if (::network.request) {
        if (IsHostAfk())update = UpdateMatch;
    }else {
        if (!::network.inst && timeout++ > 360) {
            ::LOBBY.SetLobbyUserState(user_state);
            ::print("match connection fail\n");
            ::network.Terminate();
            timeout = 0;
            update = UpdateMatch;
        }
    }
}

function UpdateWaitServer() {
    if (::network.request) {
        direct = null;
        ::network.AcceptMatch();
        update = UpdateIdle;
    }
}

function UpdateDirectJoin() {
    // The match (or the stream, for a spectator) is starting.
    if (::network.ready || (::network.is_watch && ::network.inst)) {
        direct = null;
        update = UpdateIdle;
        return;
    }
    switch (::network.return_code) {
        case 1: return FailDirect(::menu.common.GetMessageText("error_busy"));
        case 2: return FailDirect(::menu.common.GetMessageText("error_version"));
        case 3: return FailDirect(::menu.common.GetMessageText("error_watch"));
        case 4: return FailDirect(::menu.common.GetMessageText("error_ready"));
        case 5: return FailDirect("This player has blocked you.");
    }
    // 15 s without an answer, or 30 s connected without the host accepting.
    if (timeout++ > (::network.inst ? 1800 : 900))
        FailDirect(::network.inst ? "The host did not accept the match." : "No answer from the host.");
}
