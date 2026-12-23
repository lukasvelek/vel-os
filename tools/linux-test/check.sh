# make test-linux (M50a): everyday Linux tools together
exec 2>&1
set -e
d=$(mktemp -d)
cd "$d"
mkdir -p src/deep
i=0; while [ $i -lt 50 ]; do echo "line $i of a file" > src/deep/$i.txt; i=$((i + 1)); done
[ "$(find src -name '*.txt' | wc -l)" = 50 ]
[ "$(grep -rl 'line 7 ' src)" = src/deep/7.txt ]
tar -czf a.tgz src && mkdir out && tar -xzf a.tgz -C out
diff -r src out/src
# an archive may not write through a symlink it brought along
mkdir evil victim && ln -s ../victim evil/link && tar -cf evil.tar evil
rm evil/link && mkdir evil/link && echo gotcha > evil/link/file && tar -rf evil.tar evil/link/file
mkdir trap && { tar -xf evil.tar -C trap || true; } && [ -z "$(ls victim)" ] && [ ! -e trap/victim ]
sed -i 's/line/LINE/' out/src/deep/3.txt
! diff -q src/deep/3.txt out/src/deep/3.txt > /dev/null
export HOME=$d GIT_CONFIG_NOSYSTEM=1
git init -q -b main repo
cd repo
git config user.name test && git config user.email test@example.invalid
cp ../src/deep/*.txt . && git add . && git commit -q -m "first commit"
git checkout -q -b side && git mv 1.txt one.txt && git commit -q -m "second commit"
[ "$(git log --oneline | wc -l)" = 2 ] && [ "$(git ls-files | sort | tail -n 1)" = one.txt ]
git fsck
cd / && rm -r "$d"
echo "linux: tools ok"
