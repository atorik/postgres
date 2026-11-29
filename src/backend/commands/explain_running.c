/*-------------------------------------------------------------------------
 *
 * explain_running.c
 *	  Explain query plans during execution
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994-5, Regents of the University of California
 *
 * IDENTIFICATION
 *	  src/backend/commands/explain_running.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/xact.h"
#include "commands/explain.h"
#include "commands/explain_format.h"
#include "commands/explain_running.h"
#include "commands/explain_state.h"
#include "executor/executor.h"
#include "miscadmin.h"
#include "nodes/nodeFuncs.h"
#include "storage/proc.h"
#include "storage/procarray.h"
#include "storage/procsignal.h"
#include "utils/backend_status.h"
#include "utils/injection_point.h"

/*
 * Unlike other interrupts, a plan logging request is not fulfilled in
 * ProcessInterrupts() itself, because running EXPLAIN code at an arbitrary
 * CHECK_FOR_INTERRUPTS() is unsafe.  Instead, it is handled in two steps:
 * the plan nodes are first wrapped with ExecProcNodeFirst, and the plan is
 * logged later when a wrapped node is entered.  Each step is driven by its
 * own flag:
 *
 * LogQueryPlanPending (declared in miscadmin.h) is set by the signal handler
 * and makes ProcessInterrupts() call ProcessLogQueryPlanInterrupt(), which
 * wraps the plan nodes of the running query with ExecProcNodeFirst.  It is
 * cleared as soon as the wrapping starts, so that reentering
 * ProcessInterrupts() before the plan is actually logged does not wrap the
 * whole plan tree again for nothing.  Note that, despite its name, it does
 * not stay set until the plan is logged: like other XxxPending flags, it only
 * means that the interrupt is waiting to be processed by ProcessInterrupts().
 *
 * LogQueryPlanAtNodeEntry is set once the plan nodes have been wrapped, and
 * makes ExecProcNodeFirst call LogQueryPlan() on the next entry into a plan
 * node, where the executor state is consistent enough to run EXPLAIN code.
 * It is cleared at the beginning of LogQueryPlan(), since the request is
 * being fulfilled from that point on.
 */
bool		LogQueryPlanAtNodeEntry = false;

/* Is plan node wrapping for query plan logging currently in progress? */
static bool WrapNodesInProgress = false;

static bool wrapExecProcNode(PlanState *ps, void *context);

/*
 * Wrap all the underlying ExecProcNode with ExecProcNodeFirst.
 */
static bool
wrapExecProcNode(PlanState *ps, void *context)
{
	if (ps == NULL)
		return false;

	ExecSetExecProcNode(ps, ps->ExecProcNodeReal);

	return planstate_tree_walker(ps, wrapExecProcNode, context);
}

/*
 * Handle receipt of an interrupt indicating logging the plan of the currently
 * running query.
 *
 * All the actual work is deferred to ProcessLogQueryPlanInterrupt(),
 * because we cannot safely emit a log message inside the signal handler.
 */
void
HandleLogQueryPlanInterrupt(void)
{
	InterruptPending = true;
	LogQueryPlanPending = true;
	/* latch will be set by procsignal_sigusr1_handler */
}

/*
 * Actual plan logging function.
 */
void
LogQueryPlan(void)
{
	ExplainState *es;
	MemoryContext cxt;
	MemoryContext old_cxt;
	QueryDesc  *queryDesc;

	LogQueryPlanAtNodeEntry = false;

	queryDesc = GetCurrentQueryDesc();

	if (queryDesc == NULL)
		return;

	cxt = AllocSetContextCreate(CurrentMemoryContext,
								"log_query_plan temporary context",
								ALLOCSET_DEFAULT_SIZES);
	old_cxt = MemoryContextSwitchTo(cxt);

	es = NewExplainState();
	es->running = true;

	PG_TRY();
	{
		ExplainStringAssemble(es, queryDesc, es->format, false, -1);

		ereport(LOG_SERVER_ONLY,
				errmsg("query and its plan for queryid " INT64_FORMAT " running on backend with PID %d are:\n%s",
					   queryDesc->plannedstmt->queryId, MyProcPid,
					   es->str->data));
	}
	PG_FINALLY();
	{
		MemoryContextSwitchTo(old_cxt);
		MemoryContextDelete(cxt);
	}
	PG_END_TRY();
}

/*
 * Process the request for logging query plan at CHECK_FOR_INTERRUPTS().
 *
 * Since executing EXPLAIN-related code at an arbitrary CHECK_FOR_INTERRUPTS()
 * point is potentially unsafe, this function just wraps the nodes of
 * ExecProcNode with ExecProcNodeFirst, which logs query plan if requested.
 * This way ensures that EXPLAIN-related code is executed only during
 * ExecProcNodeFirst, where it is considered safe.
 */
void
ProcessLogQueryPlanInterrupt(void)
{
	QueryDesc  *querydesc;

	LogQueryPlanPending = false;

	/* Ignore requests when no query is executing. */
	querydesc = GetCurrentQueryDesc();
	if (querydesc == NULL)
		return;

	/*
	 * Exit immediately if wrapping plan is already in progress. This prevents
	 * recursive calls, which could occur if logging is requested repeatedly
	 * and rapidly, potentially leading to infinite recursion and crash.
	 */
	if (WrapNodesInProgress)
		return;

	WrapNodesInProgress = true;

	PG_TRY();
	{
		INJECTION_POINT("log-query-interrupt", NULL);

		/*
		 * Wrap ExecProcNodes with ExecProcNodeFirst, which logs query plan
		 * when LogQueryPlanAtNodeEntry is true.
		 */
		(void) wrapExecProcNode(querydesc->planstate, NULL);

		LogQueryPlanAtNodeEntry = true;
	}
	PG_FINALLY();
	{
		WrapNodesInProgress = false;
	}
	PG_END_TRY();
}

/*
 * Clean up any unfulfilled plan logging request when leaving an executor
 * level (ExecutorRun or ExecutorFinish).
 *
 * outerQueryDesc is the QueryDesc of the enclosing query level that becomes
 * current again, or NULL if no query is executing any longer.
 */
void
LogQueryPlanAtExecutorExit(QueryDesc *outerQueryDesc)
{
	if (!LogQueryPlanPending && !LogQueryPlanAtNodeEntry)
		return;

	if (outerQueryDesc == NULL)
	{
		/*
		 * No query remains whose plan could be logged.  Discard the request
		 * so that it does not carry over to the next query.
		 */
		LogQueryPlanAtNodeEntry = false;
		LogQueryPlanPending = false;
	}
	else
	{
		/*
		 * An outer query level is still executing, so let it fulfill the
		 * request instead.  Only the nodes of the query level we are leaving
		 * may have been wrapped by ProcessLogQueryPlanInterrupt(), so turn
		 * the request back into a pending one and re-arm InterruptPending, so
		 * that the next CHECK_FOR_INTERRUPTS() wraps the nodes of the
		 * now-current query.
		 */
		LogQueryPlanAtNodeEntry = false;
		LogQueryPlanPending = true;
		InterruptPending = true;
	}
}

/*
 * Signal a backend process to log the query plan of the running query.
 *
 * By default, only superusers are allowed to signal a backend to log its
 * plan because the output is written to the server log, which in many cases
 * can only be read by superusers.
 * Additional roles can be permitted with GRANT.
 */
Datum
pg_log_query_plan(PG_FUNCTION_ARGS)
{
	int			pid = PG_GETARG_INT32(0);
	PGPROC	   *proc;
	PgBackendStatus *be_status = NULL;

	proc = BackendPidGetProc(pid);

	if (proc != NULL)
		be_status = pgstat_get_beentry_by_proc_number(proc->vxid.procNumber);

	if (proc == NULL || be_status == NULL || be_status->st_procpid != pid)
	{
		/*
		 * This is just a warning so a loop-through-resultset will not abort
		 * if one backend terminated on its own during the run.
		 */
		ereport(WARNING,
				(errmsg("PID %d is not a PostgreSQL backend process", pid)));
		PG_RETURN_BOOL(false);
	}

	if (be_status->st_backendType != B_BACKEND)
	{
		ereport(WARNING,
				(errmsg("PID %d is not a PostgreSQL client backend process", pid)));
		PG_RETURN_BOOL(false);
	}

	if (SendProcSignal(pid, PROCSIG_LOG_QUERY_PLAN, proc->vxid.procNumber) < 0)
	{
		ereport(WARNING,
				(errmsg("could not send signal to process %d: %m", pid)));
		PG_RETURN_BOOL(false);
	}

	PG_RETURN_BOOL(true);
}
