// SQUIROLL_AUTO_CONNECT=menu_host / menu_join (menu_watch = spectate): play a real online match through
// the network menu, character select, all rounds and the rematch, with the
// button presses supplied by SQUIROLL_AUTOPILOT. Only observes and starts the
// connection; it never writes battle state.
// SQUIROLL_AUTO_CONNECT=lobby_host / lobby_join: the same through the lobby server in netcode.ini
// (lobby_ignore: a host that never answers the request).
// SQUIROLL_AUTO_CONNECT=menu_options: choose the next value of two options in the network menu and
// report what the setting became; a second start shows whether it was saved.
// SQUIROLL_AUTO_CONNECT=replay:<file>: play that replay back and report the same.
local driver = {
    ticks = 0
    last = ""
    started = false
    function Update() {
        ++ticks;
        if (!started && ticks == 120) {
            started = true;
            local mode = ::setting.network.auto_connect;
            if (mode == "menu_options") {
                foreach (name in ["input_delay", "hide_name"]) foreach (p in ::menu.network.page) foreach (it in p.item) {
                    if (!("str_label" in it) || it.str_label != name) continue;
                    local before = it.ptr.get(), shown = it.elem.val.cursor.val;
                    it.OnClick();
                    it.elem.val.cursor.val = (shown + 1) % it.elem.val.values.len();
                    ::menu.network.common_callback_ok();
                    ::menu.network.Update = ::menu.network.UpdateMain;
                    ::print("[testdrv] option " + name + ": was " + before + " (shown " + shown + "), now " + it.ptr.get() + "\n");
                }
                return;
            }
            if (mode.find("replay:") == 0) {
                local param = ::vs.InitializeParam();
                if (!::replay.Load(mode.slice(7))) {
                    ::print("[testdrv] cannot load " + mode + "\n");
                    return;
                }
                ::replay.GetUserData(param, param.param_list);
                ::vs.Initialize(param);
                return;
            }
            ::network.local_device_id = ::setting.network.device_id;
            if (::setting.network.auto_connect == "menu_host") {
                ::config.network.hosting_port = ::setting.network.peer_port;
                ::UI.Network.Buttons.StartHost();
            } else if (mode.find("lobby_") == 0) {
                ::config.network.hosting_port = ::setting.network.peer_port;
                if (mode == "lobby_join") ++::config.network.hosting_port;   // both may run on one PC
                ::config.network.upnp = false;
                ::setting.network.auto_accept = mode == "lobby_host";
                ::netplay.BeginMatchmaking(0, mode != "lobby_join");
            } else ::UI.Network.Buttons.Join(::setting.network.peer_ip, ::setting.network.peer_port, mode == "menu_watch");
        }
        local scene = "other";
        local top = ::loop.env_stack.len() ? ::loop.env_stack.top() : null;
        if (top == ::menu.network)scene = "network menu";
        else if (top == ::menu.title)scene = "title";
        else if (top == ::menu.character_select)scene = "character select";
        else if (top == ::menu.watch)scene = "waiting for the stream";
        else if (top == ::vs || top == ::watch)scene = "battle state=" + ::battle.state + " wins=" + ::battle.win[0] + "-" + ::battle.win[1];
        scene += " connected=" + (::network.inst != null);
        if (scene != last) {
            last = scene;
            local extra = "";
            if ((top == ::vs || top == ::watch) && ::battle.team.len() == 2 && ::battle.team[0] && ::battle.team[1])
                extra = " life=" + ::battle.team[0].life + "/" + ::battle.team[1].life + " time=" + ::battle.time;
            ::print("[testdrv] " + ticks + " " + scene + extra + "\n");
        }
    }
};
::loop.AddTask(driver);
