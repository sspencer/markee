// Scripting markee from Go (stdlib only, zero external modules).
//
// Usage:
//   go run examples/clients/go_demo.go
//   MARKEE_URL=http://127.0.0.1:7433 MARKEE_TOKEN=secret go run examples/clients/go_demo.go
package main

import (
	"bytes"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"os"
	"strings"
	"time"
)

type client struct {
	baseURL string
	token   string
	http    *http.Client
}

func (c *client) call(method, path string, body any, out any) error {
	var r io.Reader
	if body != nil {
		b, err := json.Marshal(body)
		if err != nil {
			return err
		}
		r = bytes.NewReader(b)
	}
	req, err := http.NewRequest(method, c.baseURL+path, r)
	if err != nil {
		return err
	}
	if body != nil {
		req.Header.Set("Content-Type", "application/json")
	}
	if c.token != "" {
		req.Header.Set("Authorization", "Bearer "+c.token)
	}
	resp, err := c.http.Do(req)
	if err != nil {
		return err
	}
	defer resp.Body.Close()
	data, err := io.ReadAll(resp.Body)
	if err != nil {
		return err
	}
	if resp.StatusCode >= 400 {
		return fmt.Errorf("%s %s -> HTTP %d: %s", method, path, resp.StatusCode, string(data))
	}
	if out != nil && len(data) > 0 {
		return json.Unmarshal(data, out)
	}
	return nil
}

func main() {
	base := os.Getenv("MARKEE_URL")
	if base == "" {
		base = "http://127.0.0.1:7433"
	}
	c := &client{
		baseURL: strings.TrimRight(base, "/"),
		token:   os.Getenv("MARKEE_TOKEN"),
		http:    &http.Client{Timeout: 10 * time.Second},
	}

	var info struct {
		Width  int `json:"width"`
		Height int `json:"height"`
	}
	if err := c.call("GET", "/info", nil, &info); err != nil {
		fmt.Fprintf(os.Stderr, "Error: %v\n", err)
		os.Exit(1)
	}
	if info.Width == 0 {
		info.Width = 72
	}
	fmt.Printf("Connected to markee (%dx%d) at %s\n", info.Width, info.Height, c.baseURL)

	// 1. Draw a scene with icon, text, and a sparkline.
	sx := info.Width - 28
	if sx < 40 {
		sx = 40
	}
	ops := []map[string]any{
		{"op": "clear"},
		{"op": "icon", "name": "play", "x": 2, "y": 4, "color": "#00add8"},
		{"op": "text", "x": 12, "y": 1, "text": "GO LANG", "font": "3x5", "color": "#00add8"},
		{"op": "text", "x": 12, "y": 9, "text": "READY", "font": "3x5", "color": "#c8d0dc"},
		{"op": "sparkline", "x": sx, "y": 2, "w": 26, "h": 12, "values": []int{1, 4, 3, 7, 9, 8, 12, 11}, "color": "#5dc9e2"},
	}
	if err := c.call("POST", "/draw?transition=fade", ops, nil); err != nil {
		fmt.Fprintf(os.Stderr, "Error: %v\n", err)
		os.Exit(1)
	}
	time.Sleep(2 * time.Second)

	// 2. Show a 3-second transient notification (previous scene auto-restores).
	notify := map[string]any{
		"text":  "HELLO GO!",
		"color": "#5dc9e2",
		"ttl":   3,
		"sound": "chime",
	}
	if err := c.call("POST", "/notify", notify, nil); err != nil {
		fmt.Fprintf(os.Stderr, "Error: %v\n", err)
		os.Exit(1)
	}
	time.Sleep(3200 * time.Millisecond)

	// 3. Interactive click counter via long-polling /events.
	type eventsResp struct {
		LastID int `json:"last_id"`
		Events []struct {
			Type string `json:"type"`
		} `json:"events"`
	}
	var ev eventsResp
	if err := c.call("GET", "/events?since=0", nil, &ev); err != nil {
		fmt.Fprintf(os.Stderr, "Error: %v\n", err)
		os.Exit(1)
	}
	since := ev.LastID
	clicks := 0
	drawCounter := func() error {
		return c.call("POST", "/draw", []map[string]any{
			{"op": "clear"},
			{"op": "text", "y": 1, "text": "CLICK MARKEE", "font": "3x5", "color": "#9aa4b0"},
			{"op": "text", "y": 8, "text": fmt.Sprintf("CLICKS: %d", clicks), "font": "6x8", "color": "#00add8"},
		}, nil)
	}
	if err := drawCounter(); err != nil {
		fmt.Fprintf(os.Stderr, "Error: %v\n", err)
		os.Exit(1)
	}
	fmt.Println("Click the markee display (Ctrl-C to exit)...")
	for {
		ev = eventsResp{}
		if err := c.call("GET", fmt.Sprintf("/events?since=%d&wait=5000", since), nil, &ev); err != nil {
			fmt.Fprintf(os.Stderr, "Error: %v\n", err)
			os.Exit(1)
		}
		if ev.LastID > since {
			since = ev.LastID
		}
		for _, item := range ev.Events {
			if item.Type == "click" || item.Type == "button" {
				clicks++
				_ = drawCounter()
			}
		}
	}
}
