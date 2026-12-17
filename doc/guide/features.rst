Feature Checklist
=================

The PMIx Standard defines a broad set of interfaces, but the flux-pmix
shell plugin implements a subset.  This document details what features of
the Standard 5.0 [#std]_ are implemented.  When this depends on
flux-pmix having been built with a particular openpmix server version,
this is noted.
:doc:`openpmix_interop` describes what happens when the openpmix server
and client versions differ.

The sections follow the chapters of the Standard.

Every server version flux-pmix builds against, 3.2.3 and later,
provides each implemented feature, and every client since 2.1 can use
it, except as noted.  A feature marked **no** is one the server
answers with ``PMIX_ERR_NOT_SUPPORTED``.  Where the note gives an
OpenPMIx version, that is the server version from which flux-pmix
could add the feature.

Initialization and Finalization
-------------------------------

Chapter 4 of the Standard, Client Initialization and Finalization.  A
client connects to the server in its job shell when it initializes.

.. list-table::
   :header-rows: 1
   :widths: 30 8 42

   * - Feature
     - Status
     - Notes

   * - :func:`PMIx_Init`, :func:`PMIx_Finalize`
     - yes
     - The server admits only the job owner.  See AUTHENTICATION in
       :man7:`flux-shell-pmix`.

Data Access and Sharing
-----------------------

Chapter 5 of the Standard, Data Access and Sharing.  A client stores
data with :func:`PMIx_Put` and :func:`PMIx_Commit`, and a fence
carries it to the other ranks.

.. list-table::
   :header-rows: 1
   :widths: 30 8 42

   * - Feature
     - Status
     - Notes

   * - :func:`PMIx_Put`, :func:`PMIx_Commit`, :func:`PMIx_Get`
     - yes
     -

   * - :func:`PMIx_Get` of a key not exchanged in a fence
     - yes
     - Honors ``PMIX_TIMEOUT``.

The Standard calls the second case a direct modex: a get of a key that
a rank on another node has put but not yet exchanged through a fence.
The get waits for the first commit of the target.  Open MPI uses a
direct modex when ``pmix_base_async_modex`` is set.

Reserved Keys
-------------

Chapter 6 of the Standard, Reserved Keys.  The server registers these
keys when the job starts, and a client reads them with
:func:`PMIx_Get` without a request to the server.  The realm is the
one the Standard assigns to the key.

The Standard has no minimum set of keys for bootstrap.  The nearest
thing is section 17.2.3.1, which lists the keys a host "shall"
register in each realm, and chapter 5, which says a host need not
provide every documented key but must give those it provides the
documented meaning.  flux-pmix registers the 17.2.3.1 set except
the keys marked **no** below.  :const:`PMIX_MAX_PROCS` and
:const:`PMIX_SERVER_NSPACE` are on the list too, but OpenPMIx fills
them in when the host does not, so a client finds them.

.. list-table::
   :header-rows: 1
   :widths: 12 40 8 20

   * - Realm
     - Key
     - Status
     - Notes

   * - Session
     - :const:`PMIX_UNIV_SIZE`
     - yes
     - The job size.

   * - Session
     - :const:`PMIX_SESSION_ID`
     - yes
     - Needs a 5.0 client.

   * - Job
     - :const:`PMIX_JOBID`
     - yes
     - The Flux job id.

   * - Job
     - :const:`PMIX_JOB_SIZE`, :const:`PMIX_JOB_NUM_APPS`, :const:`PMIX_NUM_NODES`,
       :const:`PMIX_NODE_LIST`
     - yes
     -

   * - Job
     - :const:`PMIX_TMPDIR`, :const:`PMIX_NSDIR`, :const:`PMIX_TDIR_RMCLEAN`
     - yes
     - :const:`PMIX_NSDIR` is a directory under :const:`PMIX_TMPDIR`,
       which the shell removes at job exit.

   * - Job
     - :const:`PMIX_ANL_MAP`
     - yes
     - The PMI-1 process map.

   * - Application
     - :const:`PMIX_APPNUM`, :const:`PMIX_WDIR`, :const:`PMIX_APP_ARGV`
     - yes
     - :const:`PMIX_WDIR` and :const:`PMIX_APP_ARGV` are not found by
       a 3.2 client on a 4.x server.

   * - Node
     - :const:`PMIX_HOSTNAME`, :const:`PMIX_NODEID`, :const:`PMIX_LOCAL_SIZE`,
       :const:`PMIX_LOCAL_PEERS`, :const:`PMIX_LOCALLDR`
     - yes
     - For every node.

   * - Node
     - :const:`PMIX_LOCAL_PROCS`, :const:`PMIX_NODE_OVERSUBSCRIBED`
     - yes
     - Needs a 4.0 client.  For every node.

   * - Process
     - :const:`PMIX_LOCAL_RANK`, :const:`PMIX_NODE_RANK`, :const:`PMIX_NODEID`,
       :const:`PMIX_APPNUM`, :const:`PMIX_GLOBAL_RANK`, :const:`PMIX_APP_RANK`,
       :const:`PMIX_SPAWNED`, :const:`PMIX_REINCARNATION`, :const:`PMIX_HOSTNAME`
     - yes
     - For every rank.  :const:`PMIX_NODEID` of a remote rank needs a
       5.0 client.

   * - Node
     - :const:`PMIX_NODE_SIZE`
     - no
     - Counts processes of every job on the node.

   * - Process
     - :const:`PMIX_CPUSET`, :const:`PMIX_LOCALITY_STRING`,
       :const:`PMIX_PACKAGE_RANK`
     - no
     - Flux binds tasks after the server starts.

   * - Process
     - :const:`PMIX_PROCDIR`
     - no
     -

A key registered for every node or rank can be asked about a remote
node or rank.

Query Operations
----------------

Chapter 7 of the Standard, Query Operations.  A client asks the
server for a list of keys, and the server answers what it can from
its own data and hands the rest to its host.  flux-pmix takes the
rest in its query callback, looks up each key on its own, and
answers the ones it has.

.. list-table::
   :header-rows: 1
   :widths: 30 8 42

   * - Feature
     - Status
     - Notes

   * - :func:`PMIx_Query_info`
     - yes
     - The keys it answers are listed below.

The Standard requires no particular key.  Section 7.1.2 says an
unsupported key is handled like one that cannot be found, and
section 17.3.18 lists every key the host may answer as optional.
The keys are those of section 7.1.4.

.. list-table::
   :header-rows: 1
   :widths: 40 8 32

   * - Key
     - Status
     - Notes

   * - :const:`PMIX_QUERY_STABLE_ABI_VERSION`,
       :const:`PMIX_QUERY_PROVISIONAL_ABI_VERSION`
     - yes
     - Answered in the client.  Needs a 4.2 client.

   * - :const:`PMIX_QUERY_ATTRIBUTE_SUPPORT`
     - yes
     - Answered in the server.  Needs a 4.0 client.

   * - :const:`PMIX_QUERY_AVAIL_SERVERS`
     - no
     - The server writes no rendezvous file.

   * - :const:`PMIX_QUERY_NUM_PSETS`, :const:`PMIX_QUERY_PSET_NAMES`
     - no
     - Open MPI Sessions queries these.

   * - :const:`PMIX_QUERY_PSET_MEMBERSHIP`
     - no
     - The members of a process set.

   * - :const:`PMIX_QUERY_NAMESPACES`,
       :const:`PMIX_QUERY_NAMESPACE_INFO`
     - yes
     - This job only.

   * - :const:`PMIX_QUERY_JOB_STATUS`
     - no
     - The status of the job.

   * - :const:`PMIX_QUERY_PROC_TABLE`,
       :const:`PMIX_QUERY_LOCAL_PROC_TABLE`
     - yes
     - A task on a node whose shell has exited is in the table as
       terminated, with pid 0 and exit code 0.  Its real exit code
       is not known.

   * - :const:`PMIX_TIME_REMAINING`
     - yes
     - Not found if the job has no time limit, or if the time is more
       than a ``uint32_t`` can hold.

   * - :const:`PMIX_QUERY_SUPPORTED_KEYS`
     - yes
     - What the callback answers.

   * - :const:`PMIX_QUERY_SUPPORTED_QUALIFIERS`
     - no
     -

   * - :const:`PMIX_QUERY_SPAWN_SUPPORT`,
       :const:`PMIX_QUERY_DEBUG_SUPPORT`,
       :const:`PMIX_QUERY_AUTHORIZATIONS`
     - no
     - What the host supports.

   * - :const:`PMIX_QUERY_QUEUE_LIST`, :const:`PMIX_QUERY_QUEUE_STATUS`,
       :const:`PMIX_QUERY_ALLOC_STATUS`
     - no
     - The scheduler and the allocation.

   * - :const:`PMIX_QUERY_MEMORY_USAGE`,
       :const:`PMIX_AVAIL_PHYS_MEMORY`, :const:`PMIX_DAEMON_MEMORY`,
       :const:`PMIX_CLIENT_AVG_MEMORY`
     - no
     - Memory use.

A reserved key of chapter 6 may also be queried.  The client
answers it from its copy of the job data, like :func:`PMIx_Get`,
when a :const:`PMIX_PROCID` qualifier names the job or a rank.
Without one the key is looked up under no rank, which matches
nothing, and it goes to the callback, which does not answer it.

MPI Sessions in Open MPI 5.0 and later queries the process set
count and names at :func:`MPI_Session_init` and tolerates the error.
It parses :const:`PMIX_QUERY_PSET_NAMES` as a comma separated
string, as OpenPMIx documents it, where the Standard says an array
of strings.  It adds :const:`PMIX_QUERY_REFRESH_CACHE`, which
OpenPMIx 4.2.5 and later ignores: the client and server each answer
what they can from their own data before asking further.

The keys marked **no** that describe the scheduler and the
allocation would need a request to the Flux instance.
:const:`PMIX_QUERY_AVAIL_SERVERS` is answered in the client from the
rendezvous files servers write for tools, which the job shell's server
does not write, so the answer is empty.

A query names one or more keys.  The client answers what it can and
sends the rest to the server.  If the callback has no answer for any
of them, the query fails as a whole: the client discards its own
answers on an error from the server.

A call with one query returns the answers.  A call with several queries
returns a :const:`PMIX_QUERY_RESULTS` array for each query that has
answers.  The array starts with the qualifiers of the query.

Synchronization
---------------

Chapter 8 of the Standard, Synchronization.

.. list-table::
   :header-rows: 1
   :widths: 30 8 42

   * - Feature
     - Status
     - Notes

   * - :func:`PMIx_Fence`
     - yes
     - Over the whole job or any subset of its ranks.

A fence over the ranks of one node completes in OpenPMIx without
reaching the host.  Any other fence is an exchange among the shells
that host its ranks.  The exchange uses the job dictionary from the
jobdict shell plugin in flux-core.  A fence over ranks in a different
namespace fails with ``PMIX_ERR_NOT_SUPPORTED``.

Publish/Lookup Operations
-------------------------

Chapter 9 of the Standard, Publish/Lookup Operations.

.. list-table::
   :header-rows: 1
   :widths: 30 8 42

   * - Feature
     - Status
     - Notes

   * - :func:`PMIx_Publish`, :func:`PMIx_Lookup`, :func:`PMIx_Unpublish`
     - no
     -

Event Notification
------------------

Chapter 10 of the Standard, Event Notification.

.. list-table::
   :header-rows: 1
   :widths: 30 8 42

   * - Feature
     - Status
     - Notes

   * - :func:`PMIx_Register_event_handler`,
       :func:`PMIx_Deregister_event_handler`
     - yes
     -

   * - :func:`PMIx_Notify_event`
     - yes
     - Delivered to the tasks of the job.  See the ranges below.

The server delivers an event to the clients on its node that registered
for it.  If the range is wider than the node, the shell sends the event
to the other shells in the range, and their servers deliver it to their
clients.  This is the server's ``notify_event`` callback.

.. list-table::
   :header-rows: 1
   :widths: 30 50

   * - Range
     - Delivered to

   * - :const:`PMIX_RANGE_LOCAL`
     - The tasks on the node of the source.

   * - :const:`PMIX_RANGE_NAMESPACE`, :const:`PMIX_RANGE_SESSION`,
       :const:`PMIX_RANGE_GLOBAL`, :const:`PMIX_RANGE_UNDEF`
     - All tasks of the job.  A shell knows only its job, so an event
       does not reach other jobs.  An event with no range is
       :const:`PMIX_RANGE_UNDEF`, and the shell treats it as
       :const:`PMIX_RANGE_GLOBAL`.

   * - :const:`PMIX_RANGE_CUSTOM`
     - The tasks of this job that :const:`PMIX_EVENT_CUSTOM_RANGE`
       lists.

   * - :const:`PMIX_RANGE_PROC_LOCAL`, :const:`PMIX_RANGE_RM`
     - Not sent to other nodes.

The shell of the source logs each event as a shell warning.  A shell
whose tasks have all exited may be gone, and then its node misses later
events.

Process Management
------------------

Chapter 12 of the Standard, Process Management.

.. list-table::
   :header-rows: 1
   :widths: 30 8 42

   * - Feature
     - Status
     - Notes

   * - :func:`PMIx_Abort`
     - yes
     - Raises a fatal job exception.

   * - :func:`PMIx_Spawn`
     - no
     - :func:`MPI_Comm_spawn` does not work.

   * - :func:`PMIx_Connect`, :func:`PMIx_Disconnect`
     - no
     -

   * - :func:`PMIx_Load_topology`
     - yes
     - Returns the topology the server shares.  See TOPOLOGY in
       :man7:`flux-shell-pmix`.

The status passed to :func:`PMIx_Abort` is in the exception message
but does not become the job's exit code.

Job Management and Reporting
----------------------------

Chapter 13 of the Standard, Job Management and Reporting.

.. list-table::
   :header-rows: 1
   :widths: 30 8 42

   * - Feature
     - Status
     - Notes

   * - :func:`PMIx_Allocation_request`
     - no
     -

   * - :func:`PMIx_Job_control`
     - no
     - Open MPI sends this at startup and tolerates the error.

   * - :func:`PMIx_Process_monitor`
     - no
     -

   * - :func:`PMIx_Log`
     - yes
     - See LOGGING in :man7:`flux-shell-pmix`.

Process Sets and Groups
-----------------------

Chapter 14 of the Standard, Process Sets and Groups.

.. list-table::
   :header-rows: 1
   :widths: 30 8 42

   * - Feature
     - Status
     - Notes

   * - :const:`PMIX_PSET_NAMES`, :const:`PMIX_PSET_MEMBERS`
     - no
     - Needs a 4.2 server.

   * - :func:`PMIx_Group_construct`, :func:`PMIx_Group_destruct`
     - partial
     - With a 4.2.4+ or 5.0 server.  The members must be in one job.
       Assigns a context ID on request.  Does not honor
       ``PMIX_TIMEOUT``.

   * - :func:`PMIx_Group_invite`, :func:`PMIx_Group_join`,
       :func:`PMIx_Group_leave`
     - no
     - Not implemented.

Open MPI 5.0 and later make each communicator with a group construct,
for example in ``MPI_Comm_create_from_group()``.  It asks for a context
ID.  The ID is unique within the job.  A 6.0 or later server uses
another group protocol, which flux-pmix does not implement.  There a
group construct fails with ``PMIX_ERR_NOT_SUPPORTED``.

Fabric Support
--------------

Chapter 15 of the Standard, Fabric Support Definitions.

.. list-table::
   :header-rows: 1
   :widths: 30 8 42

   * - Feature
     - Status
     - Notes

   * - :func:`PMIx_Fabric_register`, :func:`PMIx_Fabric_update`,
       :func:`PMIx_Fabric_deregister`
     - no
     - Needs a 4.2 server.

Security
--------

Chapter 16 of the Standard, Security.

.. list-table::
   :header-rows: 1
   :widths: 30 8 42

   * - Feature
     - Status
     - Notes

   * - :func:`PMIx_Get_credential`, :func:`PMIx_Validate_credential`
     - no
     -

Credentials are for tools that connect to a system-level server and
need more than the uid check the server library makes, so they go
with tool connections, which are unsupported.

Tools and Debuggers
-------------------

Chapter 18 of the Standard, Tools and Debuggers.

.. list-table::
   :header-rows: 1
   :widths: 30 8 42

   * - Feature
     - Status
     - Notes

   * - :func:`PMIx_tool_init`, :func:`PMIx_tool_attach_to_server`
     - no
     - Debuggers and other tools cannot attach.

   * - :func:`PMIx_IOF_pull`, :func:`PMIx_IOF_push`
     - no
     -

Beyond Standard 5.0
-------------------

OpenPMIx offers these to a server before or without the Standard
defining them.

.. list-table::
   :header-rows: 1
   :widths: 30 8 42

   * - Feature
     - Status
     - Notes

   * - :func:`PMIx_Session_control`
     - no
     - Needs a 5.0 server.

   * - :func:`PMIx_Resource_block`
     - no
     - Needs a 6.1 server.

.. [#std] PMIx Standard, version 5.0, PMIx Administrative Steering
   Committee, May 2023:
   https://github.com/pmix/pmix-standard/releases/download/v5.0/pmix-standard-v5.0.pdf
