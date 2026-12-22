# cold.sh <bindir> <workdir>: programs on files that are not cached.
# $REMOUNT unmounts and mounts the file system again before each run.
B=$1; D=$2; export PATH=$B:$PATH HOME=$D GIT_CONFIG_NOSYSTEM=1
for k in 1 2 3; do cd /; eval "$REMOUNT" || echo "REMOUNT FAILED"; cd $D/w/redis; rt cold-git-status 1 git status --short
cd /; eval "$REMOUNT"; cd $D/w/redis; rt cold-grep-tree 1 git grep -c redisCommand
cd /; eval "$REMOUNT"; cd $D; rt cold-read-30MB 1 cat w.tar; done; cd /; echo COLDDONE
