package main

// Character load checker.
// Parent mode (-checkchars) scans a chars folder and runs worker processes
// (-checkchild) that load and compile each character the same way the engine
// does at match start. Failures are written to one log file per character.

import (
	"bytes"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"runtime"
	"runtime/debug"
	"sort"
	"strconv"
	"strings"
	"time"
)

type ccEntry struct {
	name string
	def  string
}

type ccResult struct {
	kind int // 0 = ok, 1 = returned error, 2 = panic
	msg  string
}

const ccBOM = "\xEF\xBB\xBF"

func ccFlag(key, def string) string {
	if v, ok := sys.cmdFlags[key]; ok && v != "" && v != "true" {
		return v
	}
	return def
}

func ccFlagInt(key string, def int) int {
	if v, err := strconv.Atoi(ccFlag(key, "")); err == nil {
		return v
	}
	return def
}

var ccBadNameChars = regexp.MustCompile(`[\\/:*?"<>|\x00-\x1f]`)

func ccSafeName(s string) string {
	s = ccBadNameChars.ReplaceAllString(s, "_")
	s = strings.TrimRight(s, ". ")
	if s == "" {
		s = "_"
	}
	return s
}

var ccCnsLine = regexp.MustCompile(`(?im)^\s*cns\s*=`)

// A DEF file belongs to a character if it has a [Files] section with a cns entry.
func ccIsCharDef(path string) bool {
	f, err := os.Open(path)
	if err != nil {
		return false
	}
	defer f.Close()
	buf := make([]byte, 256*1024)
	n, _ := io.ReadFull(f, buf)
	buf = buf[:n]
	if !bytes.Contains(bytes.ToLower(buf), []byte("[files]")) {
		return false
	}
	return ccCnsLine.Match(buf)
}

func ccScan(root string, dir string, depth int, out *[]ccEntry, used map[string]int) {
	ents, err := os.ReadDir(dir)
	if err != nil {
		return
	}
	sort.Slice(ents, func(i, j int) bool { return ents[i].Name() < ents[j].Name() })
	var defs []string
	for _, e := range ents {
		if !e.IsDir() && strings.EqualFold(filepath.Ext(e.Name()), ".def") {
			if ccIsCharDef(filepath.Join(dir, e.Name())) {
				defs = append(defs, e.Name())
			}
		}
	}
	if len(defs) > 0 {
		dirName := filepath.Base(dir)
		for _, d := range defs {
			base := strings.TrimSuffix(d, filepath.Ext(d))
			name := dirName
			if !strings.EqualFold(base, dirName) {
				name = dirName + "_" + base
			}
			name = ccSafeName(name)
			key := strings.ToLower(name)
			used[key]++
			if used[key] > 1 {
				name = fmt.Sprintf("%s_%d", name, used[key])
			}
			*out = append(*out, ccEntry{name: name, def: filepath.ToSlash(filepath.Join(dir, d))})
		}
		return
	}
	if depth >= 6 {
		return
	}
	for _, e := range ents {
		if e.IsDir() {
			ccScan(root, filepath.Join(dir, e.Name()), depth+1, out, used)
		}
	}
}

func ccReadList(path string) []ccEntry {
	data, err := os.ReadFile(path)
	if err != nil {
		return nil
	}
	var out []ccEntry
	for _, line := range strings.Split(string(data), "\n") {
		line = strings.TrimRight(line, "\r")
		if line == "" {
			continue
		}
		p := strings.SplitN(line, "\t", 2)
		if len(p) == 2 {
			out = append(out, ccEntry{name: p[0], def: p[1]})
		}
	}
	return out
}

func ccWriteLog(outDir, sub string, e ccEntry, title, body, engineOut string) {
	dir := filepath.Join(outDir, sub)
	os.MkdirAll(dir, 0755)
	var sb strings.Builder
	sb.WriteString(ccBOM)
	fmt.Fprintf(&sb, "Character: %s\r\nDEF: %s\r\nType: %s\r\nTime: %s\r\n\r\n", e.name, e.def, title, time.Now().Format("2006-01-02 15:04:05"))
	sb.WriteString(strings.ReplaceAll(body, "\n", "\r\n"))
	if strings.TrimSpace(engineOut) != "" {
		sb.WriteString("\r\n\r\n--- engine output ---\r\n")
		sb.WriteString(strings.ReplaceAll(engineOut, "\n", "\r\n"))
	}
	os.WriteFile(filepath.Join(dir, e.name+".log"), []byte(sb.String()), 0644)
}

func ccTail(path string, max int) string {
	data, err := os.ReadFile(path)
	if err != nil {
		return ""
	}
	if len(data) > max {
		data = data[len(data)-max:]
	}
	return string(data)
}

// Reads complete new lines appended to the progress file.
func ccReadProgress(path string, off *int64) []string {
	f, err := os.Open(path)
	if err != nil {
		return nil
	}
	defer f.Close()
	if _, err := f.Seek(*off, io.SeekStart); err != nil {
		return nil
	}
	data, _ := io.ReadAll(f)
	last := bytes.LastIndexByte(data, '\n')
	if last < 0 {
		return nil
	}
	*off += int64(last + 1)
	var lines []string
	for _, l := range strings.Split(string(data[:last]), "\n") {
		l = strings.TrimSpace(l)
		if l != "" {
			lines = append(lines, l)
		}
	}
	return lines
}

// ---------------------------------------------------------------------------
// Parent
// ---------------------------------------------------------------------------

func runCharCheckParent() {
	root := ccFlag("-checkchars", "chars")
	outDir := ccFlag("-checkout", "check_logs")
	batch := ccFlagInt("-checkbatch", 300)
	if batch < 1 {
		batch = 300
	}
	timeout := time.Duration(ccFlagInt("-checktimeout", 120)) * time.Second
	from := ccFlagInt("-checkfrom", 0)
	_, quiet := sys.cmdFlags["-checkquiet"]

	os.MkdirAll(outDir, 0755)
	progressTxt := filepath.Join(outDir, "progress.txt")
	say := func(s string) {
		fmt.Println(s)
		os.WriteFile(progressTxt, []byte(ccBOM+s+"\r\n"), 0644)
	}

	var entries []ccEntry
	ccScan(root, root, 0, &entries, map[string]int{})
	n := len(entries)
	if n == 0 {
		msg := "No characters found in: " + root
		say(msg)
		if !quiet {
			ShowErrorDialog(msg)
		}
		os.Exit(1)
	}
	var lb strings.Builder
	for _, e := range entries {
		lb.WriteString(e.name + "\t" + e.def + "\n")
	}
	listPath := filepath.ToSlash(filepath.Join(outDir, "_list.txt"))
	os.WriteFile(listPath, []byte(lb.String()), 0644)

	csvPath := filepath.Join(outDir, "summary.csv")
	if from == 0 {
		os.WriteFile(csvPath, []byte(ccBOM+"result,name,def\r\n"), 0644)
	}
	addCsv := func(kind string, e ccEntry) {
		f, err := os.OpenFile(csvPath, os.O_APPEND|os.O_CREATE|os.O_WRONLY, 0644)
		if err == nil {
			fmt.Fprintf(f, "%s,\"%s\",\"%s\"\r\n", kind, strings.ReplaceAll(e.name, "\"", "\"\""), strings.ReplaceAll(e.def, "\"", "\"\""))
			f.Close()
		}
	}

	exe, err := os.Executable()
	if err != nil {
		say("Cannot find own executable: " + err.Error())
		os.Exit(1)
	}

	start := time.Now()
	counts := map[string]int{}
	stderrPath := filepath.Join(outDir, "_child_stderr.txt")
	scratchPath := filepath.Join(outDir, "_charerr.tmp")
	idx := from
	lastReport := time.Now()

	for idx < n {
		progPath := filepath.ToSlash(filepath.Join(outDir, "_progress_child.txt"))
		os.Remove(progPath)
		errFile, _ := os.Create(stderrPath)
		args := []string{
			"-checkchild", listPath,
			"-checkstart", strconv.Itoa(idx),
			"-checkcount", strconv.Itoa(batch),
			"-checkout", filepath.ToSlash(outDir),
			"-checkprog", progPath,
			"-windowed", "-nosound", "-nomusic", "-nojoy",
		}
		cmd := exec.Command(exe, args...)
		if errFile != nil {
			cmd.Stderr = errFile
		}
		if err := cmd.Start(); err != nil {
			say("Failed to start worker: " + err.Error())
			os.Exit(1)
		}
		waitCh := make(chan error, 1)
		go func() { waitCh <- cmd.Wait() }()

		var off int64
		cur, lastEnd := -1, -1
		done, hung := false, false
		lastActivity := time.Now()
		limit := timeout
		if limit < 120*time.Second {
			limit = 120 * time.Second // startup (window, GL, config) can be slow
		}
		var exitErr error

		handle := func(lines []string) {
			for _, l := range lines {
				f := strings.Fields(l)
				if len(f) == 0 {
					continue
				}
				switch f[0] {
				case "B":
					if len(f) > 1 {
						cur, _ = strconv.Atoi(f[1])
						limit = timeout
					}
				case "E":
					if len(f) > 2 {
						i, _ := strconv.Atoi(f[1])
						k, _ := strconv.Atoi(f[2])
						lastEnd = i
						if k == 1 {
							counts["error"]++
							addCsv("error", entries[i])
						} else if k == 2 {
							counts["panic"]++
							addCsv("panic", entries[i])
						}
					}
				case "DONE":
					done = true
				}
			}
		}

		ticker := time.NewTicker(100 * time.Millisecond)
	wait:
		for {
			select {
			case exitErr = <-waitCh:
				break wait
			case <-ticker.C:
				lines := ccReadProgress(progPath, &off)
				if len(lines) > 0 {
					lastActivity = time.Now()
					handle(lines)
				}
				if lastEnd >= 0 && time.Since(lastReport) > 2*time.Second {
					lastReport = time.Now()
					say(fmt.Sprintf("%d / %d checked, panic %d, error %d, crash %d, hang %d (%s)",
						lastEnd+1, n, counts["panic"], counts["error"], counts["crash"], counts["hang"],
						time.Since(start).Round(time.Second)))
				}
				if time.Since(lastActivity) > limit {
					hung = true
					cmd.Process.Kill()
					exitErr = <-waitCh
					break wait
				}
			}
		}
		ticker.Stop()
		handle(ccReadProgress(progPath, &off))
		if errFile != nil {
			errFile.Close()
		}

		if done && exitErr == nil {
			idx += batch
			continue
		}

		// Worker died or hung
		if cur < 0 {
			msg := "Worker failed before checking any character.\n\n" + ccTail(stderrPath, 4000)
			say(msg)
			if !quiet {
				ShowErrorDialog(msg)
			}
			os.Exit(1)
		}
		if cur > lastEnd && cur < n {
			e := entries[cur]
			title, kind := "process crashed", "crash"
			reason := fmt.Sprintf("The worker process exited unexpectedly while loading this character.\nExit status: %v", exitErr)
			if hung {
				title, kind = "no response (hang)", "hang"
				reason = fmt.Sprintf("The worker stopped responding for %d seconds and was killed.\n(for example a dialog waiting for input, or an endless loop)", int(timeout.Seconds()))
			}
			engineOut := ccTail(scratchPath, 8000) + "\n" + ccTail(stderrPath, 4000)
			ccWriteLog(outDir, "crash", e, title, reason, engineOut)
			counts[kind]++
			addCsv(kind, e)
			idx = cur + 1
		} else {
			// Nothing to blame. Move on to avoid looping forever.
			idx = cur + 1
		}
	}

	failed := counts["panic"] + counts["error"] + counts["crash"] + counts["hang"]
	summary := fmt.Sprintf("Done: %d characters checked in %s.\nFailed: %d (panic %d, load/compile error %d, process crash %d, hang %d)\nLogs: %s\\crash and %s\\error, list: %s",
		n-from, time.Since(start).Round(time.Second), failed, counts["panic"], counts["error"], counts["crash"], counts["hang"], outDir, outDir, csvPath)
	say(summary)
	if !quiet {
		ShowInfoDialog(summary, "Ikemen GO char check")
	}
	os.Exit(0)
}

// ---------------------------------------------------------------------------
// Child
// ---------------------------------------------------------------------------

func ccRunTask(f func()) (pv any, stack string) {
	defer func() {
		if r := recover(); r != nil {
			pv = r
			stack = string(debug.Stack())
		}
	}()
	f()
	return
}

// Mirrors what the loader does for a fighter at match start: char load, then state compile.
func ccCheckOne(def string) (res ccResult) {
	defer func() {
		if r := recover(); r != nil {
			res = ccResult{kind: 2, msg: fmt.Sprintf("panic: %v\n\n%s", r, debug.Stack())}
		}
	}()
	sys.workingChar = nil
	sys.workingState = nil
	sys.chars[0] = nil
	sys.cgi[0] = newCharGlobalInfo()
	gi := &sys.cgi[0]
	p := newChar(0, 0)
	p.memberNo = 0
	p.selectNo = 0
	p.teamside = 0
	p.stillLoading = true
	defer func() {
		p.stillLoading = false
	}()
	if err := p.load(def, gi); err != nil {
		return ccResult{kind: 1, msg: "load error: " + err.Error()}
	}
	states, err := newCharCompiler().Compile(p, def, gi)
	if err != nil {
		return ccResult{kind: 1, msg: "compile error: " + err.Error()}
	}
	gi.states = states
	return ccResult{}
}

// Runs one check on a worker goroutine while this (main) thread serves the
// GPU/main-thread tasks the loader queues, as the engine's own main loop does.
func ccCheckWithPump(def string) ccResult {
	resCh := make(chan ccResult, 1)
	go func() { resCh <- ccCheckOne(def) }()
	var res ccResult
	var taskPanic string
	run := func(f func()) {
		if pv, st := ccRunTask(f); pv != nil && taskPanic == "" {
			taskPanic = fmt.Sprintf("panic in main-thread task: %v\n\n%s", pv, st)
		}
	}
loop:
	for {
		select {
		case res = <-resCh:
			break loop
		case f := <-sys.mainThreadTask:
			run(f)
		}
	}
	for {
		select {
		case f := <-sys.mainThreadTask:
			run(f)
			continue
		default:
		}
		break
	}
	if taskPanic != "" {
		if res.kind == 0 {
			res = ccResult{kind: 2, msg: taskPanic}
		} else {
			res.msg += "\n\n" + taskPanic
		}
	}
	return res
}

func runCharCheckChild() {
	listFile := ccFlag("-checkchild", "")
	outDir := ccFlag("-checkout", "check_logs")
	progPath := ccFlag("-checkprog", filepath.Join(outDir, "_progress_child.txt"))
	start := ccFlagInt("-checkstart", 0)
	count := ccFlagInt("-checkcount", 300)
	entries := ccReadList(listFile)
	end := start + count
	if end > len(entries) {
		end = len(entries)
	}

	prog, err := os.OpenFile(progPath, os.O_CREATE|os.O_WRONLY|os.O_APPEND, 0644)
	chk(err)
	defer prog.Close()
	scratchPath := filepath.Join(outDir, "_charerr.tmp")
	scratch, err := os.OpenFile(scratchPath, os.O_CREATE|os.O_RDWR|os.O_TRUNC, 0644)
	chk(err)
	realStderr := os.Stderr
	os.Stderr = scratch
	defer func() { os.Stderr = realStderr }()

	for i := start; i < end; i++ {
		e := entries[i]
		scratch.Truncate(0)
		scratch.Seek(0, io.SeekStart)
		fmt.Fprintf(prog, "B %d\n", i)
		res := ccCheckWithPump(e.def)
		if res.kind != 0 {
			engineOut := ccTail(scratchPath, 8000)
			if res.kind == 2 {
				ccWriteLog(outDir, "crash", e, "panic (would crash the game)", res.msg, engineOut)
			} else {
				ccWriteLog(outDir, "error", e, "load/compile error", res.msg, engineOut)
			}
		}
		fmt.Fprintf(prog, "E %d %d\n", i, res.kind)
		if (i-start)%100 == 99 {
			runtime.GC()
		}
	}
	fmt.Fprintln(prog, "DONE")
}
