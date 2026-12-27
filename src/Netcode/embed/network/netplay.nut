room_name <- ["Free","Novice","Veteran","EU","NA","SA","Asia","Dev"];

::manbow.CompileFile("squiroll/network/netplay_core.nut",this);
::manbow.CompileFile("squiroll/network/netplay_update.nut",this);

Init();

// What online play is doing between the network menu and the match. The menu is
// locked while this is set, the popups show it, and B always goes back.
//   "lobby"  connecting to the lobby server
//   "wait"   hosting in the lobby             "find"   looking for a host
//   "meet"   found one, connecting to it
//   "prompt" somebody asks for a match        "asked"  waiting for their answer
//   "host" / "join" / "watch"                 the same by address
//   "start"  the match (or the stream) is loading
phase <- null;
abort <- null;     // a reason to give up, set from inside a network callback

function IsBusy() {
    return phase != null;
}

function Enter(name, func) {
    phase = name;
    update = func;
    timeout = 0;
}

// Give up whatever is pending and go back to the menu.
function Stop(message = null) {
    if (!phase)return;
    if (phase == "asked")try ::network.inst.SendToParent({message = "nvm"}) catch(e);
    if (user_state == ::LOBBY.WAIT_INCOMMING)::lobby.dec_user_count();
    user_state = ::LOBBY.NO_OPERATION;
    ::LOBBY.SetLobbyUserState(user_state);
    ::network.Terminate();
    phase = null;
    update = UpdateIdle;
    if (message)::Dialog(0, message);
}

// The menu closes: for a match, or because the player leaves it.
function Leave() {
    if (phase && phase != "start")return Stop();
    phase = null;
    user_state = ::LOBBY.NO_OPERATION;
}

function BeginMatchmaking(lobby,host = true) {
    SetLobby(lobby);
    Enter("lobby", function() {
        if (::input_all.b1 == 1)return Stop();
        if (::LOBBY.GetNetworkState() != 2) {
            Check();
            if (timeout++ > 600)Stop(Text("lobby_failed"));
            return;
        }
        if (host) {
            if (!Server().Open(::config.network.hosting_port,0,true))
                return Stop(::format(Text("port_used"), ::config.network.hosting_port));
            Enter("wait", UpdateMatch);
        } else if (Client().JoinLobby())Enter("find", UpdateMatch);
    });
}

function SetLobby(idx) {
    ::config.network.lobby_name = room_name[idx];
    ::config.Save();
    time_stamp = ::manbow.timeGetTime() - 9000;
    ::LOBBY.Close();
}

// Direct (by address) connections.
function Host() {
    ::network.use_lobby = false;
    ::punch.reset_ip();
    if (!::network.StartupServer(::config.network.hosting_port,1)) {
        ::network.Terminate();
        return false;
    }
    Enter("host", UpdateWaitServer);
    return true;
}

function Connect(addr,port,mode) {
    ::config.network.target_host = addr;
    ::config.network.target_port = port;
    ::config.Save();
    return ::network.StartupClient(addr,port,mode);
}

function ConnectDirect(addr,port,watch) {
    ::network.use_lobby = false;
    if (!Connect(addr,port,watch ? 3 : 2)) {
        ::network.Terminate();
        return false;
    }
    Enter(watch ? "watch" : "join", UpdateDirectJoin);
    return true;
}

function FoundMatch() {
    local host = ::LOBBY.GetMatchHost();
    if (host != "") {
        ::LOBBY.SetLobbyUserState(::LOBBY.NO_OPERATION);
        ::network.Terminate();
        return host;
    }
    return null;
}

function IsConnecting() {
    if (::LOBBY.GetLobbyUserState() == 102) {
        if (timeout++ > 360) {
            if (retry_count++ > 5)::LOBBY.SetLobbyUserState(::LOBBY.MATCHING);
            ::LOBBY.SetLobbyUserState(user_state);
            timeout = 0;
            return 2;
        }
        return 1;
    }
    return 0;
}

// Look for another host after one that did not answer.
function SearchAgain() {
    ::LOBBY.Connect("","","",::config.network.lobby_name,::config.network.lobby_name);
    user_state = ::LOBBY.MATCHING;
    ::LOBBY.SetLobbyUserState(user_state);
    Enter("find", UpdateMatch);
}

// Listen again after a request that came to nothing.
function WaitAgain() {
    ::network.Terminate();
    ::LOBBY.Connect("","","",::config.network.lobby_name,::config.network.lobby_name);
    user_state = ::LOBBY.WAIT_INCOMMING;
    ::LOBBY.SetLobbyUserState(user_state);
    if (!::network.StartupServer(::config.network.hosting_port, 0))
        return Stop(::format(Text("port_used"), ::config.network.hosting_port));
    Enter("wait", UpdateMatch);
}

function GetHost(str) {
    local ret = {ip="",port=-1};
    local delim = str.find(":");
    if (!delim)return ret;
    ret.ip = str.slice(0,delim);
    ret.port = str.slice(delim+1);
    return ret;
}

// ---- texts ----

function Text(key) {
    return ::menu.network.item_table.current()[key][0];
}

function OpponentName() {
    local name = ::network.request ? ::network.request.name : "";
    return name == "" || ::setting.network.hide_opponent_name ? Text("opponent") : name;
}

// The line at the top of the screen, null when there is nothing to say.
function StatusText() {
    switch (phase) {
        case "lobby": return Text("lobby_connecting");
        case "wait": return Text("wait_match");
        case "find": return Text("find_match");
        case "meet":
        case "join":
        case "watch": return Text("joining");
        case "host":
            local str = Text("wait_match") + "\\n";
            if (!::setting.network.hide_ip && ::punch.ip_available())return str + ::punch.get_ip();
            return str + "port " + ::config.network.hosting_port;
    }
    return null;
}

// The box in the middle, null when nobody asks for a match.
function RequestText() {
    if (!::network.request || (phase != "prompt" && phase != "asked"))return null;
    return ::format(Text(phase), OpponentName(), ::network.GetDelay(), ::math.fmax(0, 30 - timeout / 60).tointeger());
}

::loop.AddTask(this);
