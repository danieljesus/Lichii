package main

import (
	"context"
	"database/sql"
	"encoding/json"
	"io"
	"net/http"
	"strings"
	"unicode/utf8"
)

// What players write back to an answer. A reply belongs to one report, and is deleted with it.

const (
	maxReply         = 1000
	maxReplyBytes    = 16 << 10
	maxReportReplies = 20
	shownReplies     = 20
)

type playerReply struct {
	ReportID  string `json:"report_id"`
	Text      string `json:"text"`
	CreatedAt string `json:"created_at"`
}

// takeReply saves what a player wrote. It works without an answer too, because the answer can be taken back while the
// player types.
func (s *server) takeReply(w http.ResponseWriter, r *http.Request) error {
	key, err := reportKey(w, r)
	if err != nil {
		return err
	}
	raw, err := io.ReadAll(io.LimitReader(r.Body, maxReplyBytes+1))
	if err != nil {
		return errBodyLost
	}
	var body struct {
		Text string `json:"text"`
	}
	if len(raw) > maxReplyBytes || json.Unmarshal(raw, &body) != nil {
		return invalid("the body is not a valid reply")
	}
	text := strings.TrimSpace(body.Text)
	if utf8.RuneCountInString(text) > maxReply {
		return invalid("text must have at most 1000 characters")
	}
	if text = strings.TrimSpace(clean(text, maxReply)); text == "" {
		return invalid("text is empty")
	}
	ctx := context.WithoutCancel(r.Context())
	s.mu.Lock()
	defer s.mu.Unlock()
	u, err := s.authorize(ctx, r.PathValue("id"), key)
	if err != nil {
		return err
	}
	// The app sends a reply again when no answer came back. The same words to another answer are another reply.
	var problemAnswer string
	if err := s.db.QueryRowContext(ctx, "SELECT coalesce((SELECT p.answer FROM reports r JOIN problems p ON p.id=r.problem_id WHERE r.id=?),'')",
		u.id).Scan(&problemAnswer); err != nil {
		return err
	}
	var count int
	var repeated bool
	if err := s.db.QueryRowContext(ctx, "SELECT count(*), coalesce(max(text=? AND answer=?),0) FROM replies WHERE report_id=?",
		text, problemAnswer, u.id).Scan(&count, &repeated); err != nil {
		return err
	}
	if repeated {
		return s.replyOutcome(ctx, w, u)
	}
	if count >= maxReportReplies {
		return &failure{status: 409, code: "too_many_replies", message: "this report has too many replies"}
	}
	now := s.now()
	sender := s.replyLimits.sender(r)
	if err := s.replyLimits.check(sender, now); err != nil {
		return err
	}
	if err := s.write(ctx, func(tx *sql.Tx) error {
		_, err := tx.ExecContext(ctx, "INSERT INTO replies (report_id, text, answer, created_at) VALUES (?,?,?,?)", u.id, text, problemAnswer, now.Unix())
		return err
	}); err != nil {
		return err
	}
	s.replyLimits.add(sender, "", now)
	return s.replyOutcome(ctx, w, u)
}

// replies gives the newest replies first, of one report or of every report in a problem.
func (s *server) replies(ctx context.Context, where string, value any) ([]playerReply, error) {
	rows, err := s.db.QueryContext(ctx, "SELECT y.report_id, y.text, y.created_at FROM replies y JOIN reports r ON r.id=y.report_id WHERE "+where+
		" ORDER BY y.id DESC LIMIT ?", value, shownReplies)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	list := []playerReply{}
	for rows.Next() {
		var p playerReply
		var at int64
		if err := rows.Scan(&p.ReportID, &p.Text, &at); err != nil {
			return nil, err
		}
		p.CreatedAt = timestamp(at)
		list = append(list, p)
	}
	return list, rows.Err()
}
