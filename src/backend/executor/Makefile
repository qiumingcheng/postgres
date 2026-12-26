#-------------------------------------------------------------------------
#
# Makefile--
#    Makefile for executor
#
# IDENTIFICATION
#    src/backend/executor/Makefile
#
#-------------------------------------------------------------------------

subdir = src/backend/executor
top_builddir = ../../..
include $(top_builddir)/src/Makefile.global

OBJS = \
	graph_fixed.o \
	execAmi.o \
	execAsync.o \
	execCurrent.o \
	execExpr.o \
	execExprInterp.o \
	execGrouping.o \
	execIndexing.o \
	execJunk.o \
	execMain.o \
	execParallel.o \
	execPartition.o \
	execProcnode.o \
	execReplication.o \
	execSRF.o \
	execScan.o \
	execTuples.o \
	execUtils.o \
	functions.o \
	graph_batch.o \
	graph_btree_provider.o \
	graph_meet.o \
	graph_bidirectional.o \
	graph_path_cost.o \
	graph_paths.o \
	graph_traverse.o \
	graph_traverse_store.o \
	graph_weighted.o \
	graph_provider.o \
	graph_pgq.o \
	graph_pgq_plan.o \
	instrument.o \
	nodeAgg.o \
	nodeAppend.o \
	nodeBitmapAnd.o \
	nodeBitmapHeapscan.o \
	nodeBitmapIndexscan.o \
	nodeBitmapOr.o \
	nodeCtescan.o \
	nodeCustom.o \
	nodeForeignscan.o \
	nodeFunctionscan.o \
	nodeGather.o \
	nodeGatherMerge.o \
	nodeGroup.o \
	nodeHash.o \
	nodeHashjoin.o \
	nodeIncrementalSort.o \
	nodeIndexonlyscan.o \
	nodeIndexscan.o \
	nodeLimit.o \
	nodeLockRows.o \
	nodeMaterial.o \
	nodeMemoize.o \
	nodeMergeAppend.o \
	nodeMergejoin.o \
	nodeModifyTable.o \
	nodeNamedtuplestorescan.o \
	nodeNestloop.o \
	nodeProjectSet.o \
	nodeRecursiveunion.o \
	nodeResult.o \
	nodeSamplescan.o \
	nodeSeqscan.o \
	nodeSetOp.o \
	nodeSort.o \
	nodeSubplan.o \
	nodeSubqueryscan.o \
	nodeTableFuncscan.o \
	nodeTidrangescan.o \
	nodeTidscan.o \
	nodeUnique.o \
	nodeValuesscan.o \
	nodeWindowAgg.o \
	nodeWorktablescan.o \
	spi.o \
	tqueue.o \
	tstoreReceiver.o

include $(top_srcdir)/src/backend/common.mk
