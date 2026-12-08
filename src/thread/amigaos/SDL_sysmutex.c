/*
    SDL - Simple DirectMedia Layer
    Copyright (C) 1997-2009 Sam Lantinga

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



/* An implementation of mutexes using exec SignalSemaphores.
 *
 * This used to be built on an SDL_sem, whose wait gives up when the task
 * receives CTRL-C. SDL_mutexP() ignored that and carried on as if it held
 * the lock, so the following SDL_mutexV() raised the count to 2 and the mutex
 * stopped excluding anybody (e.g. CTRL-C in the Shell while the main task was
 * waiting for the event queue lock). A SignalSemaphore can't be interrupted,
 * nests for the owning task by itself, and is the same as the SDL2 port. */
#include "SDL.h"
#include "SDL_error.h"
#include "SDL_mutex.h"
#include "../SDL_thread_c.h"

#include <exec/semaphores.h>
#include <proto/exec.h>

struct SDL_mutex {
	struct SignalSemaphore sem;
};

/* Create a mutex */
SDL_mutex *SDL_CreateMutex(void)
{
	SDL_mutex *mutex;

#ifdef DEBUG_THREADS
	SDL_LogDebugMsgchar("SDL_CreateMutex()\n");
#endif

#ifdef DISABLE_THREADS
	SDL_LogWarningMsgchar("Threading is disabled\n");
	return NULL;
#else
	/* Allocate mutex memory */
	mutex = (SDL_mutex *)SDL_malloc(sizeof(*mutex));
	if ( mutex ) {
		SDL_memset(mutex, 0, sizeof(*mutex));
		InitSemaphore(&mutex->sem);
	} else {
		SDL_OutOfMemory();
	}

	return mutex;
#endif /* DISABLE_THREADS */
}

/* Free the mutex */
void SDL_DestroyMutex(SDL_mutex *mutex)
{
#ifdef DEBUG_THREADS
	SDL_LogDebugMsgchar("SDL_DestroyMutex()\n");
#endif

	if ( mutex ) {
		SDL_free(mutex);
	}
}

/* Lock the mutex */
int SDL_mutexP(SDL_mutex *mutex)
{
#ifdef DISABLE_THREADS
	SDL_LogWarningMsgchar("Threading is disabled\n");
	return 0;
#else
	if ( mutex == NULL ) {
		SDL_SetError("Passed a NULL mutex");
		return -1;
	}

	/* Nests if this task already holds it */
	ObtainSemaphore(&mutex->sem);

	return 0;
#endif /* DISABLE_THREADS */
}

/* Unlock the mutex */
int SDL_mutexV(SDL_mutex *mutex)
{
#ifdef DISABLE_THREADS
	SDL_LogWarningMsgchar("[SDL_mutexV]: Threading is disabled\n");
	return 0;
#else
	if ( mutex == NULL ) {
		SDL_SetError("Passed a NULL mutex");
		return -1;
	}

	/* If we don't own the mutex, we can't unlock it: releasing a
	   SignalSemaphore that another task holds would corrupt it. Reading
	   ss_Owner unlocked is safe here, it can only equal us if we hold it. */
	if ( mutex->sem.ss_Owner != FindTask(NULL) ) {
		SDL_SetError("mutex not owned by this thread");
		return -1;
	}

	ReleaseSemaphore(&mutex->sem);

	return 0;
#endif /* DISABLE_THREADS */
}
