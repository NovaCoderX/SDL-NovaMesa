/*
 SDL - Simple DirectMedia Layer
 Copyright (C) 1997-2006 Sam Lantinga

 This library is free software; you can redistribute it and/or
 modify it under the terms of the GNU Lesser General Public
 License as published by the Free Software Foundation; either
 version 2.1 of the License, or (at your option) any later version.

 This library is distributed in the hope that it will be useful,
 but WITHOUT ANY WARRANTY; without even the implied warranty of
 MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 Lesser General Public License for more details.

 You should have received a copy of the GNU Lesser General Public
 License along with this library; if not, write to the Free Software
 Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA

 Sam Lantinga
 slouken@libsdl.org
 */

#include "SDL.h"
#include "SDL_thread.h" 
#include "../SDL_timer_c.h"

// Amiga includes.
#include <proto/exec.h>
#include <proto/timer.h>
#include <exec/ports.h>

extern void SDL_SYS_SetThreadPriority(SDL_Thread *thread, int priority);

/* Reply port for the two shared requests. They never do any I/O themselves,
   they only lend their io_Device/io_Unit to SDL_Delay(), the semaphore
   timeouts and the timer thread (which reply to ports of their own), so this
   port needs no signal bit: PA_IGNORE, no owning task. A CreateMsgPort() port
   would take a signal bit from the task calling SDL_Init(), and SDL_Quit()
   from a different task would then free a bit it never allocated. */
static struct MsgPort msgPort;

static void init_msgport(void) {
	SDL_memset(&msgPort, 0, sizeof(msgPort));
	msgPort.mp_Node.ln_Type = NT_MSGPORT;
	msgPort.mp_Flags = PA_IGNORE;
	msgPort.mp_SigTask = NULL;
	msgPort.mp_MsgList.lh_Head = (struct Node *) &msgPort.mp_MsgList.lh_Tail;
	msgPort.mp_MsgList.lh_Tail = NULL;
	msgPort.mp_MsgList.lh_TailPred = (struct Node *) &msgPort.mp_MsgList.lh_Head;
}

/* The proto/timer.h inline stubs (ReadEClock) require this exact global symbol */
struct Device *TimerBase = NULL;

/* EClock value at SDL_StartTicks() and the EClock frequency, for SDL_GetTicks */
static struct EClockVal startClock;
static ULONG eclockFreq = 1;

// Used by Threads, can't be static!
struct timerequest *timerReq[2] = { NULL, NULL };

/* Data to handle a single periodic alarm */
/* volatile: written by one task and polled by the other */
static volatile int timerThreadAlive = 0;
static SDL_Thread *timerThread = NULL;
static struct Task *timerParentTask = NULL;

/* Closes and frees whatever SDL_StartTicks() managed to set up, leaving every
   pointer NULL so that nothing (SDL_Delay, the semaphore code, SDL_FinishTicks)
   can ever see a dangling request or port. */
static void free_ticks(void) {
	int i;

	TimerBase = NULL;

	for (i = 1; i >= 0; i--) {
		if (timerReq[i]) {
			if (timerReq[i]->tr_node.io_Device) {
				CloseDevice((struct IORequest* )timerReq[i]);
			}
			DeleteIORequest((struct IORequest* )timerReq[i]);
			timerReq[i] = NULL;
		}
	}
}

void SDL_StartTicks(void) {
#ifdef DEBUG_TIMERS
    SDL_LogDebugMsgchar("SDL_StartTicks()\n");
#endif

	init_msgport();

	timerReq[0] = (struct timerequest*) CreateIORequest(&msgPort, sizeof(struct timerequest));
	timerReq[1] = (struct timerequest*) CreateIORequest(&msgPort, sizeof(struct timerequest));
	if (!timerReq[0] || !timerReq[1]) {
		SDL_SetError("Could not create IO Request for the Timer");
		free_ticks();
		return;
	}

	if (OpenDevice(TIMERNAME, UNIT_VBLANK, (struct IORequest *)timerReq[0], 0) != 0) {
		timerReq[0]->tr_node.io_Device = NULL; /* not opened: don't CloseDevice it */
		SDL_SetError("Can't open timer device UNIT_VBLANK");
		free_ticks();
		return;
	}

	if (OpenDevice(TIMERNAME, UNIT_MICROHZ, (struct IORequest *)timerReq[1], 0) != 0) {
		timerReq[1]->tr_node.io_Device = NULL; /* not opened: don't CloseDevice it */
		SDL_SetError("Can't open timer device UNIT_MICROHZ");
		free_ticks();
		return;
	}

	TimerBase = timerReq[0]->tr_node.io_Device;

	/* Capture the start time; SDL_GetTicks() counts from here */
	eclockFreq = ReadEClock(&startClock);
	if (!eclockFreq) {
		eclockFreq = 1;
	}
}

void SDL_FinishTicks(void) {
#ifdef DEBUG_TIMERS
    SDL_LogDebugMsgchar("SDL_FinishTicks()\n");
#endif

	free_ticks();
}

Uint32 SDL_GetTicks(void) {
	struct EClockVal now;
	Uint64 delta;

	if (!TimerBase) {
		return 0; /* SDL_Init() not called yet, or already shut down */
	}

	ReadEClock(&now);
	delta = (((Uint64) now.ev_hi << 32) | now.ev_lo)
	      - (((Uint64) startClock.ev_hi << 32) | startClock.ev_lo);

	return (Uint32) ((delta * 1000) / eclockFreq);
}

/* Slow path, only used if SDL_Delay() is called before SDL_Init() (or after
   SDL_Quit()), when the shared UNIT_MICROHZ request isn't open. */
static void slow_delay(struct timeval *tv) {
	struct MsgPort *mp;
	struct timerequest *tr;

	mp = CreateMsgPort();
	if (!mp) {
		return;
	}

	tr = (struct timerequest*) CreateIORequest(mp, sizeof(struct timerequest));
	if (tr) {
		if (OpenDevice(TIMERNAME, UNIT_MICROHZ, (struct IORequest *)tr, 0) == 0) {
			tr->tr_node.io_Command = TR_ADDREQUEST;
			tr->tr_time = *tv;
			DoIO((struct IORequest* )tr);
			CloseDevice((struct IORequest* )tr);
		}
		DeleteIORequest((struct IORequest* )tr);
	}

	DeleteMsgPort(mp);
}

void SDL_Delay(Uint32 ms) {
	struct timeval tv;
	struct MsgPort port;
	struct timerequest req;
	BYTE sigBit;

	if (ms == 0) {
		return;
	}

	tv.tv_secs = ms / 1000;
	tv.tv_micro = (ms % 1000) * 1000;

	/* Fast path: borrow the device/unit of the UNIT_MICROHZ request opened once
	   in SDL_StartTicks(), with a reply port and signal bit private to the
	   calling task. Nothing is opened or allocated beyond one signal bit, and it
	   is safe to call from any SDL thread (same scheme as mywaitinit() in
	   SDL_syssem.c). */
	if (!timerReq[1] || (sigBit = AllocSignal(-1)) == -1) {
		slow_delay(&tv);
		return;
	}

	port.mp_Node.ln_Type = NT_MSGPORT;
	port.mp_Node.ln_Pri = 0;
	port.mp_Node.ln_Name = NULL;
	port.mp_Flags = PA_SIGNAL;
	port.mp_SigBit = (UBYTE) sigBit;
	port.mp_SigTask = FindTask(NULL);
	port.mp_MsgList.lh_Head = (struct Node *) &port.mp_MsgList.lh_Tail;
	port.mp_MsgList.lh_Tail = NULL;
	port.mp_MsgList.lh_TailPred = (struct Node *) &port.mp_MsgList.lh_Head;

	req.tr_node.io_Message.mn_Node.ln_Type = NT_REPLYMSG;
	req.tr_node.io_Message.mn_ReplyPort = &port;
	req.tr_node.io_Message.mn_Length = sizeof(req);
	req.tr_node.io_Device = timerReq[1]->tr_node.io_Device;
	req.tr_node.io_Unit = timerReq[1]->tr_node.io_Unit;
	req.tr_node.io_Command = TR_ADDREQUEST;
	req.tr_node.io_Flags = 0;
	req.tr_time = tv;

	DoIO((struct IORequest* )&req);

	FreeSignal(sigBit);
}

// Note - This executes in a seperate thread.
static int RunTimer(void *unused) {
	struct MsgPort *port = NULL;
	struct timerequest *request = NULL;

	/* Borrow the device/unit of the UNIT_MICROHZ request opened once in
	   SDL_StartTicks(), as SDL_Delay() does, with a reply port (and so a
	   signal bit) of this task's own. Nothing is opened, so nothing is
	   CloseDevice()d below. SDL_TimerQuit() stops this thread before
	   SDL_FinishTicks() closes the shared request. */
	if (timerReq[1]) {
		port = CreateMsgPort();
		if (port) {
			request = (struct timerequest*) CreateIORequest(port, sizeof(struct timerequest));
		}
	}

	if (!request) {
		/* Couldn't start. SDL_SYS_TimerInit() is waiting for us, so tell it
		   rather than just returning, or SDL_Init() would hang forever. (No
		   SDL_SetError() here: the error buffer is per thread, the parent
		   sets the error.) */
		if (port) {
			DeleteMsgPort(port);
		}

		timerThreadAlive = 0;
		Signal(timerParentTask, SIGBREAKF_CTRL_F);
		return -1;
	}

	request->tr_node.io_Device = timerReq[1]->tr_node.io_Device;
	request->tr_node.io_Unit = timerReq[1]->tr_node.io_Unit;
	request->tr_node.io_Command = TR_ADDREQUEST;

	// Signal parent thread that we are ready to go.
	Signal(timerParentTask, SIGBREAKF_CTRL_F);

	while (timerThreadAlive) {
		ULONG running = SDL_timer_running;

		request->tr_time.tv_secs = 0;
		request->tr_time.tv_micro = running ? 10000 : 30000;

		SendIO((struct IORequest* )request);

		if (running) {
			SDL_ThreadedTimerCheck();
		}

		WaitPort(port);
		GetMsg(port);

	}

	DeleteIORequest((struct IORequest* )request);
	DeleteMsgPort(port);

	return 0;
}

/* This is only called if the event thread is not running */
int SDL_SYS_TimerInit(void) {
	const char *env;
	int priority = 1; // Default.

#ifdef DEBUG_TIMERS	
    SDL_LogDebugMsgchar("SDL_SYS_TimerInit: Called\n");
#endif

	timerThreadAlive = 1;

	// Find the task for this process.
	timerParentTask = FindTask(NULL);

	// Clear this signal.
	SetSignal(0L, SIGBREAKF_CTRL_F);

	timerThread = SDL_CreateThread(RunTimer, NULL);
	if (!timerThread) {
		timerThreadAlive = 0;
		SDL_SetError("Thread creation failed for the Timer");
		return -1;
	}

	/* Waits for the child thread to be ready (or to have failed) */
	Wait(SIGBREAKF_CTRL_F);

	if (!timerThreadAlive) /* the thread quit too early */
	{
		/* Reap it, which also frees its bookkeeping and completion signal */
		SDL_WaitThread(timerThread, NULL);
		timerThread = NULL;
		SDL_SetError("Timer thread failed to start (out of memory or timer.device not open)");
		return -1;
	}

	// Set timer thread priority.
	env = SDL_getenv("SDL_TIMER_PRIORITY");
	if (env) {
		priority = SDL_atoi(env);
	}

	SDL_SYS_SetThreadPriority(timerThread, priority);

	return SDL_SetTimerThreaded(1);
}

void SDL_SYS_TimerQuit(void) {
#ifdef DEBUG_TIMERS	    
	SDL_LogDebugMsgchar("SDL_SYS_TimerQuit: Called\n");
#endif

	timerThreadAlive = 0;
	if (timerThread) {
		// I think this means that the parent (application) thread should wait until the timer thread has finished (no timeout).
		SDL_WaitThread(timerThread, NULL);

		timerThread = NULL;
	}
}

// These should never be called!
int SDL_SYS_StartTimer(void) {
	SDL_SetError("Internal logic error: AmigaOS uses a threaded timer");
	return -1;
}

void SDL_SYS_StopTimer(void) {
	SDL_SetError("Internal logic error: AmigaOS uses a threaded timer");
}
