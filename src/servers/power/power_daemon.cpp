/*
 * Copyright 2013, Jérôme Duval, korli@users.berlios.de.
 * Copyright 2014, Rene Gollent, rene@gollent.com.
 * Copyright 2005, Nathan Whitehorn.
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 *
 * Distributed under the terms of the MIT License.
 */


#include "ac_monitor.h"
#include "lid_monitor.h"
#include "power_button_monitor.h"

#include <Accelerant.h>
#include <Alert.h>
#include <Catalog.h>
#include <FindDirectory.h>
#include <Invoker.h>
#include <Messenger.h>
#include <Path.h>
#include <Roster.h>
#include <Screen.h>
#include <Server.h>

#include <driver_settings.h>
#include <map>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

#include <PowerDaemonDefs.h>
#include <RosterPrivate.h>
#include <syscalls.h>
#include <system_sleep.h>


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "PowerDaemon"


using namespace BPrivate;


// How long each application gets to handle B_SYSTEM_WILL_SLEEP
static const bigtime_t kWillSleepReplyTimeout = 250000;

// The power button that woke the system may be seen as a press once the
// system is awake again: presses this soon after a wake are ignored
static const bigtime_t kPowerButtonWakeGrace = 2000000;

static const uint32 kMsgPowerButtonChoice = 'PBch';

enum power_button_action {
	kPowerButtonShutDown,
	kPowerButtonSleep,
	kPowerButtonAsk,
};


class PowerManagementDaemon : public BServer {
public:
								PowerManagementDaemon();
	virtual 					~PowerManagementDaemon();

	virtual	void				MessageReceived(BMessage* message);

private:
			void				_ReadSettings();
			void				_PowerButtonPressed();
			void				_ShutDown(bool askUser);
			void				_RequestSleep(BMessage* message);
	static	status_t			_SleepThread(void* arg);
			void				_Sleep(BMessage* request);
			void				_Broadcast(BMessage& message,
									bigtime_t replyTimeout);

			void				_EventLoop();
	static	status_t			_EventLooper(void *arg);

			thread_id			fEventThread;
			PowerMonitor*		fPowerMonitors[3];
			uint32				fMonitorCount;

			bool				fQuitRequested;
			int32				fSleeping;
			int32				fWakeRequested;
			bigtime_t			fLastWake;
			power_button_action	fPowerButtonAction;
			bool				fLidClosedSleeps;
			bool				fSuspendToRAM;
			bool				fAskingUser;
};


static const char*
wake_reason_name(uint32 reason)
{
	switch (reason) {
		case B_SYSTEM_WAKE_POWER_BUTTON:
			return "power button";
		case B_SYSTEM_WAKE_LID:
			return "lid";
		case B_SYSTEM_WAKE_KEYBOARD:
			return "keyboard";
		case B_SYSTEM_WAKE_TIMER:
			return "timer";
		case B_SYSTEM_WAKE_OTHER:
			return "other";
		default:
			return "unknown";
	}
}


/*!	Turns the screen off, if the driver can. Returns the DPMS state to
	restore after, or 0 when there is nothing to restore. A driver that
	reports a failure may still have turned the screen off, so the state is
	restored whenever it was asked to change.
*/
static uint32
screen_off()
{
	BServer* server = dynamic_cast<BServer*>(be_app);
	if (server == NULL || server->InitGUIContext() != B_OK)
		return 0;

	BScreen screen(B_MAIN_SCREEN_ID);
	if (!screen.IsValid() || (screen.DPMSCapabilites() & B_DPMS_OFF) == 0)
		return 0;

	uint32 state = screen.DPMSState();
	if (state == 0 || state == B_DPMS_OFF)
		return 0;
	status_t status = screen.SetDPMS(B_DPMS_OFF);
	if (status != B_OK) {
		syslog(LOG_INFO, "power_daemon: turning the screen off failed: %s\n",
			strerror(status));
	}
	return state;
}


static void
screen_restore(uint32 state)
{
	if (state == 0)
		return;

	BScreen screen(B_MAIN_SCREEN_ID);
	if (screen.IsValid())
		screen.SetDPMS(state);
}


int
main(void)
{
	new PowerManagementDaemon();
	be_app->Run();
	delete be_app;
	return 0;
}


PowerManagementDaemon::PowerManagementDaemon()
	:
	BServer("application/x-vnd.Haiku-powermanagement", false, NULL),
	fMonitorCount(0),
	fQuitRequested(false),
	fSleeping(0),
	fWakeRequested(0),
	fLastWake(0),
	fPowerButtonAction(kPowerButtonShutDown),
	fLidClosedSleeps(false),
	fSuspendToRAM(true),
	fAskingUser(false)
{
	_ReadSettings();

	PowerMonitor* powerButtonMonitor = new PowerButtonMonitor;
	if (powerButtonMonitor->FDs().size() > 0)
		fPowerMonitors[fMonitorCount++] = powerButtonMonitor;
	else
		delete powerButtonMonitor;

	PowerMonitor* lidMonitor = new LidMonitor;
	if (lidMonitor->FDs().size() > 0)
		fPowerMonitors[fMonitorCount++] = lidMonitor;
	else
		delete lidMonitor;

	PowerMonitor* acMonitor = new ACMonitor;
	if (acMonitor->FDs().size() > 0)
		fPowerMonitors[fMonitorCount++] = acMonitor;
	else
		delete acMonitor;

	fEventThread = spawn_thread(_EventLooper, "_power_daemon_event_loop_",
		B_NORMAL_PRIORITY, this);
	if (fEventThread < B_OK)
		return;
	if (resume_thread(fEventThread) < B_OK) {
		kill_thread(fEventThread);
		fEventThread = -1;
		return;
	}
}


PowerManagementDaemon::~PowerManagementDaemon()
{
	fQuitRequested = true;
	for (uint32 i = 0; i < fMonitorCount; i++)
		delete fPowerMonitors[i];
	status_t status;
	wait_for_thread(fEventThread, &status);
}


void
PowerManagementDaemon::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case B_GET_SYSTEM_SLEEP_INFO:
		{
			// Suspend-to-idle, the fallback for suspend to RAM, needs
			// nothing from the firmware: whether the kernel can do it
			// shows only when it is asked to
			BMessage reply(B_GET_SYSTEM_SLEEP_INFO);
			reply.AddBool("available", true);
			message->SendReply(&reply);
			break;
		}

		case B_REQUEST_SYSTEM_SLEEP:
			_RequestSleep(message);
			break;

		case kMsgPowerButton:
			_PowerButtonPressed();
			break;

		case kMsgLidClosed:
			if (fLidClosedSleeps) {
				syslog(LOG_INFO, "power_daemon: lid closed, going to sleep\n");
				_RequestSleep(message);
			}
			break;

		case kMsgPowerButtonChoice:
		{
			fAskingUser = false;
			// the buttons: "Cancel", "Suspend", "Shut down"
			int32 which = message->GetInt32("which", 0);
			if (which == 1)
				_RequestSleep(message);
			else if (which == 2)
				_ShutDown(false);
			break;
		}

		default:
			BServer::MessageReceived(message);
			break;
	}
}


/*!	~/config/settings/power_daemon, in driver_settings format:
		power_button_action shutdown|sleep|ask	(default: shutdown)
		lid_closed_action nothing|sleep		(default: nothing)
		sleep_mode suspend|light_sleep		(default: suspend)
	"suspend" suspends to RAM (ACPI S3) where the system can, and sleeps
	lightly (suspend-to-idle) where it can't; "light_sleep" always sleeps
	lightly.
	The lid monitor reads lid_closed_low_power from the same file.
*/
void
PowerManagementDaemon::_ReadSettings()
{
	BPath path;
	if (find_directory(B_USER_SETTINGS_DIRECTORY, &path) != B_OK
		|| path.Append("power_daemon") != B_OK) {
		return;
	}

	void* settings = load_driver_settings(path.Path());
	if (settings == NULL)
		return;

	const char* value = get_driver_parameter(settings, "power_button_action",
		NULL, NULL);
	if (value != NULL) {
		if (strcmp(value, "sleep") == 0)
			fPowerButtonAction = kPowerButtonSleep;
		else if (strcmp(value, "ask") == 0)
			fPowerButtonAction = kPowerButtonAsk;
		else if (strcmp(value, "shutdown") != 0) {
			syslog(LOG_WARNING, "power_daemon: unknown power_button_action "
				"\"%s\"\n", value);
		}
	}

	value = get_driver_parameter(settings, "lid_closed_action", NULL, NULL);
	if (value != NULL) {
		if (strcmp(value, "sleep") == 0)
			fLidClosedSleeps = true;
		else if (strcmp(value, "nothing") != 0) {
			syslog(LOG_WARNING, "power_daemon: unknown lid_closed_action "
				"\"%s\"\n", value);
		}
	}

	value = get_driver_parameter(settings, "sleep_mode", NULL, NULL);
	if (value != NULL) {
		if (strcmp(value, "light_sleep") == 0)
			fSuspendToRAM = false;
		else if (strcmp(value, "suspend") != 0) {
			syslog(LOG_WARNING, "power_daemon: unknown sleep_mode \"%s\"\n",
				value);
		}
	}

	unload_driver_settings(settings);
}


void
PowerManagementDaemon::_PowerButtonPressed()
{
	if (atomic_get(&fSleeping) != 0) {
		// Pressed while getting ready to sleep (the screen is already dark):
		// don't go to sleep. Once the kernel sleeps, a press wakes it and
		// does not reach us.
		atomic_set(&fWakeRequested, 1);
		return;
	}
	if (system_time() - fLastWake < kPowerButtonWakeGrace) {
		// it woke the system
		return;
	}

	switch (fPowerButtonAction) {
		case kPowerButtonShutDown:
			_ShutDown(false);
			break;

		case kPowerButtonSleep:
			syslog(LOG_INFO, "power_daemon: power button, going to sleep\n");
			_RequestSleep(CurrentMessage());
			break;

		case kPowerButtonAsk:
		{
			if (fAskingUser)
				break;
			if (InitGUIContext() != B_OK) {
				// let the registrar ask, then
				_ShutDown(true);
				break;
			}

			BAlert* alert = new BAlert(B_TRANSLATE("Power button"),
				B_TRANSLATE("Do you want to suspend or shut down the "
					"computer?"),
				B_TRANSLATE("Cancel"), B_TRANSLATE("Suspend"),
				B_TRANSLATE("Shut down"), B_WIDTH_AS_USUAL, B_WARNING_ALERT);
			alert->SetShortcut(0, B_ESCAPE);
			alert->Go(new BInvoker(new BMessage(kMsgPowerButtonChoice), this));
			fAskingUser = true;
			break;
		}
	}
}


void
PowerManagementDaemon::_ShutDown(bool askUser)
{
	BRoster roster;
	BRoster::Private rosterPrivate(roster);
	rosterPrivate.ShutDown(false, askUser, false);
}


void
PowerManagementDaemon::_RequestSleep(BMessage* message)
{
	BMessage reply(B_SYSTEM_SLEEP_REPLY);

	if (atomic_test_and_set(&fSleeping, 1, 0) != 0) {
		reply.AddInt32("status", B_BUSY);
		message->SendReply(&reply);
		return;
	}
	atomic_set(&fWakeRequested, 0);

	// The sleeping thread answers once the system is awake again, so that
	// the looper keeps answering meanwhile
	BMessage* request = DetachCurrentMessage();
	thread_id thread = spawn_thread(_SleepThread, "system sleep",
		B_NORMAL_PRIORITY, request);
	if (thread < 0) {
		reply.AddInt32("status", thread);
		request->SendReply(&reply);
		delete request;
		atomic_set(&fSleeping, 0);
		return;
	}
	resume_thread(thread);
}


status_t
PowerManagementDaemon::_SleepThread(void* arg)
{
	PowerManagementDaemon* self = static_cast<PowerManagementDaemon*>(be_app);
	self->_Sleep(static_cast<BMessage*>(arg));
	return B_OK;
}


/*!	The kernel freezes every team but this one while the system sleeps, so
	everything that needs another team (the app_server for the screen, the
	applications) happens before or after.
*/
void
PowerManagementDaemon::_Sleep(BMessage* request)
{
	bigtime_t timeout = request->GetInt64("timeout", 0);
	const char* mode = fSuspendToRAM ? "suspend to RAM" : "light sleep";
	if (timeout > 0) {
		syslog(LOG_INFO, "power_daemon: %s requested, wake after "
			"%" B_PRIdBIGTIME " us\n", mode, timeout);
	} else
		syslog(LOG_INFO, "power_daemon: %s requested\n", mode);

	BMessage willSleep(B_SYSTEM_WILL_SLEEP);
	_Broadcast(willSleep, kWillSleepReplyTimeout);
	syslog(LOG_INFO, "power_daemon: applications told about the sleep\n");

	uint32 screenState = screen_off();
	syslog(LOG_INFO, "power_daemon: screen %s\n",
		screenState != 0 ? "off" : "left as it is");

	sync();
	syslog(LOG_INFO, "power_daemon: file systems synced, sleeping\n");

	uint32 reason = B_SYSTEM_WAKE_UNKNOWN;
	status_t status = B_OK;
	bool suspended = false;
	if (atomic_get_and_set(&fWakeRequested, 0) != 0) {
		syslog(LOG_INFO, "power_daemon: power button pressed before the "
			"sleep, not sleeping\n");
		reason = B_SYSTEM_WAKE_POWER_BUTTON;
	} else {
		uint32 state = B_SYSTEM_SLEEP_IDLE;
		if (fSuspendToRAM) {
			state = B_SYSTEM_SLEEP_SUSPEND;
			status = _kern_system_sleep(state, timeout, &reason);
			if (status != B_OK && status != B_BUSY
				&& status != B_NOT_ALLOWED) {
				// The kernel did not suspend and changed nothing.
				syslog(LOG_INFO, "power_daemon: suspend to RAM failed: %s, "
					"sleeping lightly instead\n", strerror(status));
				state = B_SYSTEM_SLEEP_IDLE;
			}
		}
		if (state == B_SYSTEM_SLEEP_IDLE)
			status = _kern_system_sleep(state, timeout, &reason);
		suspended = state == B_SYSTEM_SLEEP_SUSPEND;
		mode = suspended ? "suspend to RAM" : "light sleep";
	}

	screen_restore(screenState);

	BMessage reply(B_SYSTEM_SLEEP_REPLY);
	reply.AddInt32("status", status);
	if (status == B_OK) {
		syslog(LOG_INFO, "power_daemon: woke up from %s (%s), screen "
			"restored\n", mode, wake_reason_name(reason));

		reply.AddInt32("wake reason", reason);
		reply.AddBool("suspended to RAM", suspended);

		BMessage didWake(B_SYSTEM_DID_WAKE);
		didWake.AddInt32("wake reason", reason);
		_Broadcast(didWake, 0);
	} else {
		syslog(LOG_ERR, "power_daemon: %s failed: %s, screen restored\n",
			mode, strerror(status));
	}

	request->SendReply(&reply);
	delete request;

	fLastWake = system_time();
	atomic_set(&fSleeping, 0);
}


/*!	Sends \a message to every running application but this one. With a
	\a replyTimeout, waits that long at most for each to handle it.
*/
void
PowerManagementDaemon::_Broadcast(BMessage& message, bigtime_t replyTimeout)
{
	BList teams;
	be_roster->GetAppList(&teams);

	for (int32 i = 0; i < teams.CountItems(); i++) {
		team_id team = (team_id)(addr_t)teams.ItemAt(i);
		if (team == Team())
			continue;

		BMessenger messenger(NULL, team);
		if (replyTimeout > 0) {
			BMessage reply;
			messenger.SendMessage(&message, &reply, replyTimeout,
				replyTimeout);
		} else
			messenger.SendMessage(&message, (BHandler*)NULL, 0);
	}
}


status_t
PowerManagementDaemon::_EventLooper(void* arg)
{
	PowerManagementDaemon* self = (PowerManagementDaemon*)arg;
	self->_EventLoop();
	return B_OK;
}


void
PowerManagementDaemon::_EventLoop()
{
	if (fMonitorCount == 0)
		return;

	std::map<int, PowerMonitor*> descriptorMap;

	size_t fdCount = 0;
	for (uint32 i = 0; i < fMonitorCount; i++)
		fdCount += fPowerMonitors[i]->FDs().size();

	object_wait_info info[fdCount];
	uint32 index = 0;
	for (uint32 i = 0; i < fMonitorCount; i++) {
		const std::set<int>& fds = fPowerMonitors[i]->FDs();
		for (std::set<int>::iterator it = fds.begin(); it != fds.end(); ++it) {
			info[index].object = *it;
			info[index].type = B_OBJECT_TYPE_FD;
			info[index].events = B_EVENT_READ;
			descriptorMap[*it] = fPowerMonitors[i];
			++index;
		}
	}
	while (!fQuitRequested) {
		if (wait_for_objects(info, fdCount) < B_OK)
			continue;
		// handle events and reset events
		for (uint32 i = 0; i < fdCount; i++) {
			if (info[i].events & B_EVENT_READ)
				descriptorMap[info[i].object]->HandleEvent(info[i].object);
			else
				info[i].events = B_EVENT_READ;
		}
	}
}
