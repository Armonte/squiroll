// SQUIROLL_AUTO_CONNECT=menu_host / menu_join: play a real online match through
// the network menu, character select, all rounds and the rematch, with the
// button presses supplied by SQUIROLL_AUTOPILOT. Only observes and starts the
// connection; it never writes battle state.
local driver = {
    ticks = 0
    last = ""
    started = false
    function Update() {
        ++ticks;
        if (!started && ticks == 120) {
            started = true;
            ::network.local_device_id = ::setting.network.device_id;
            if (::setting.network.auto_connect == "menu_host") {
                ::config.network.hosting_port = ::setting.network.peer_port;
                ::UI.Network.Buttons.StartHost();
            } else ::UI.Network.Buttons.Join(::setting.network.peer_ip, ::setting.network.peer_port, false);
        }
        local scene = "other";
        local top = ::loop.env_stack.len() ? ::loop.env_stack.top() : null;
        if (top == ::menu.network)scene = "network menu";
        else if (top == ::menu.title)scene = "title";
        else if (top == ::menu.character_select)scene = "character select";
        else if (top == ::vs)scene = "battle state=" + ::battle.state + " wins=" + ::battle.win[0] + "-" + ::battle.win[1];
        scene += " connected=" + (::network.inst != null);
        if (scene != last) {
            last = scene;
            ::print("[testdrv] " + ticks + " " + scene + "\n");
        }
    }
};
::loop.AddTask(driver);
