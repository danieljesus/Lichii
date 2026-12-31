package main

import (
	"encoding/json"
	"fmt"
	"strings"
	"testing"
	"time"
)

func (c *sender) reply(text string) answer {
	c.t.Helper()
	raw, _ := json.Marshal(map[string]string{"text": text})
	return c.call("POST", "/v1/reports/"+c.id+"/reply", strings.NewReader(string(raw)))
}

func (s *testServer) wantReplies(path string, want ...string) {
	s.t.Helper()
	got := []string{}
	for _, r := range s.get(path, "replies").([]any) {
		got = append(got, r.(map[string]any)["text"].(string))
	}
	if strings.Join(got, "|") != strings.Join(want, "|") {
		s.t.Fatalf("%s has %q, want %q", path, got, want)
	}
}

func TestReplyReachesTheReportAndItsProblem(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	c, problem := s.problemOf(failing(deviceLost))
	other, _ := s.problemOf(failing(deviceLost))
	s.set(problem, `{"answer":"Does it happen in handheld mode?"}`)
	s.advance(time.Minute)
	log := captureLog(t)
	sent := c.reply("  Yes.\r\nOnly <b>there</b>\u202e \x07 ").want(200, "")
	if sent.json()["id"] != c.id || strings.Contains(string(sent.raw), "Only") {
		t.Fatalf("the app gets %s", sent.raw)
	}
	other.reply("No").want(200, "")
	s.wantReplies("/reports/"+c.id, "Yes.\nOnly <b>there</b>")
	s.wantReplies("/reports/"+other.id, "No")
	s.wantReplies(problem, "No", "Yes.\nOnly <b>there</b>")
	if got := s.get(problem, "reply_count"); got != 2.0 {
		t.Fatalf("%v replies", got)
	}
	last := s.get(problem, "replies").([]any)[1].(map[string]any)
	if last["report_id"] != c.id || last["created_at"] != timestamp(s.now().Unix()) {
		t.Fatalf("reply: %v", last)
	}
	if strings.Contains(string(s.api("GET", problem+"/brief", "").raw), "there") {
		t.Fatal("the brief for Capy has a reply")
	}
	if log.String() != "" {
		t.Fatalf("a reply left log lines: %s", log)
	}
}

func TestOnlyTheKeyOfAReportCanReply(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	c, problem := s.problemOf(failing(deviceLost))
	other := *c
	other.key = newKey()
	other.reply("Hello").want(404, "not_found")
	other.key = ""
	other.reply("Hello").want(401, "key_required")
	stranger, _ := s.problemOf(failing(deviceLost))
	stranger.id = c.id
	stranger.reply("Hello").want(404, "not_found")
	s.wantReplies(problem)
}

func TestReplyIsShortPlainText(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	c, problem := s.problemOf(failing(deviceLost))
	for _, text := range []string{"", " \n ", "\u200b\x07", strings.Repeat("é", maxReply+1), strings.Repeat("é", maxReplyBytes)} {
		c.reply(text).want(400, "invalid_request")
	}
	c.call("POST", "/v1/reports/"+c.id+"/reply", strings.NewReader(`{"text":["x"]}`)).want(400, "invalid_request")
	long := strings.Repeat("\U0001F600", maxReply)
	c.reply(" "+long+" ").want(200, "")
	s.wantReplies(problem, long)
}

func TestRepeatedReplyIsSavedOnce(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	c, problem := s.problemOf(failing(deviceLost))
	s.set(problem, `{"answer":"Does it happen in handheld mode?"}`)
	c.reply("Yes").want(200, "")
	s.advance(3 * time.Hour)
	c.reply("Yes ").want(200, "")
	s.set(problem, `{"note":"asked"}`)
	c.reply("Yes").want(200, "")
	s.wantReplies(problem, "Yes")
	s.set(problem, `{"answer":"And with the mod turned off?"}`)
	s.advance(time.Hour)
	c.reply("Yes").want(200, "")
	c.reply("Yes").want(200, "")
	s.wantReplies(problem, "Yes", "Yes")
}

func TestSameWordsToAnotherProblemsAnswer(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	c, asked := s.problemOf(failing(deviceLost))
	_, moved := s.problemOf(failing(strings.ReplaceAll(deviceLost, "vk_scheduler", "vk_swapchain")))
	s.set(asked, `{"answer":"Does it happen in handheld mode?"}`)
	s.set(moved, `{"answer":"Do you use mods?"}`)
	s.advance(time.Hour)
	c.reply("Yes").want(200, "")
	s.api("POST", asked+"/merge", `{"into":`+strings.TrimPrefix(moved, "/problems/")+`}`).want(200, "")
	c.reply("Yes").want(200, "")
	c.reply("Yes").want(200, "")
	s.wantReplies(moved, "Yes", "Yes")
}

func TestReplyLimits(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	c, problem := s.problemOf(failing(deviceLost))
	for i := range repliesPerHour {
		c.reply(fmt.Sprint(i)).want(200, "")
	}
	limited := c.reply("more").want(429, "rate_limited")
	if limited.header.Get("Retry-After") != "3600" {
		t.Fatalf("Retry-After: %q", limited.header.Get("Retry-After"))
	}
	c.reply("0").want(200, "")
	// Neither uses up the other's limit.
	next := s.sender(bundle())
	next.address = c.address
	next.create().want(201, "")
	s.advance(time.Hour)
	for i := repliesPerHour; i < maxReportReplies; i++ {
		c.reply(fmt.Sprint(i)).want(200, "")
	}
	s.advance(time.Hour)
	c.reply("one too many").want(409, "too_many_replies")
	if got := len(s.get(problem, "replies").([]any)); got != maxReportReplies {
		t.Fatalf("%d replies", got)
	}
}

func (s *testServer) countReplies() (n int) {
	s.t.Helper()
	if err := s.db.QueryRow("SELECT count(*) FROM replies").Scan(&n); err != nil {
		s.t.Fatal(err)
	}
	return n
}

func TestRepliesGoWithTheirReport(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	deleted, _ := s.problemOf(failing(deviceLost))
	expired, _ := s.problemOf(failing(deviceLost))
	removed, _ := s.problemOf(failing(deviceLost))
	for _, c := range []*sender{deleted, expired, removed} {
		c.reply("Hello").want(200, "")
	}
	deleted.call("DELETE", "/v1/reports/"+deleted.id, nil).want(204, "")
	s.api("DELETE", "/reports/"+removed.id, "").want(204, "")
	if n := s.countReplies(); n != 1 {
		t.Fatalf("%d replies after two deletes", n)
	}
	s.advance(testConfig("").retention)
	expired.reply("Still here?").want(404, "not_found")
	if err := s.sweep(t.Context()); err != nil {
		t.Fatal(err)
	}
	if n := s.countReplies(); n != 0 {
		t.Fatalf("%d replies after the report expired", n)
	}
}

func TestOldDatabaseGetsReplies(t *testing.T) {
	config := testConfig(t.TempDir())
	s := startServer(t, config)
	c, problem := s.problemOf(failing(deviceLost))
	s.set(problem, `{"answer":"Which driver?","note":"kept"}`)
	if _, err := s.db.Exec("DROP TABLE replies"); err != nil {
		t.Fatal(err)
	}
	s.stop()
	for range 2 {
		s = startServer(t, config)
		c.testServer = s
		c.reply("621.47").want(200, "")
		s.wantReplies(problem, "621.47")
		if got := s.get(problem).(map[string]any); got["note"] != "kept" || got["reports"] != 1.0 {
			t.Fatalf("after the update: %v", got)
		}
		s.stop()
	}
}

func TestRepliesAreInTheBackup(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	c, problem := s.problemOf(failing(deviceLost))
	c.reply("Kept").want(200, "")
	var archive strings.Builder
	if err := writeBackup(t.Context(), s.dir, true, &archive); err != nil {
		t.Fatal(err)
	}
	config := testConfig(t.TempDir())
	if err := restoreBackup(t.Context(), config.dir, strings.NewReader(archive.String())); err != nil {
		t.Fatal(err)
	}
	startServer(t, config).wantReplies(problem, "Kept")
}
