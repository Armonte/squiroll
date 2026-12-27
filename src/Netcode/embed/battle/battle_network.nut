this.replay_pending <- false;
local network_task = {};

network_task.Update <- function (){
	if (this.team[0].input.b10 == 120 || this.team[1].input.b10 == 120)
	{
		this.ending = 1;
		::sound.StopBGM(500);
		::loop.EndWithFade();
	}
}.bindenv(this);


this.AddTask(network_task);
function Pause()
{
}

function BeginResult()
{
	// Under rollback this frame can run several times: the bridge calls
	// SaveReplay once the match is final.
	this.replay_pending = true;

	if (!::setting.network.gekko_is_active())
	{
		this.SaveReplay();
	}

	this.End();
}

function SaveReplay()
{
	if (this.replay_pending && ::config.replay.save_mode_online == 0)
	{
		::replay.Save();
	}

	this.replay_pending = false;
}

