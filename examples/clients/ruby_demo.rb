#!/usr/bin/env ruby
# frozen_string_literal: true

# Scripting markee from Ruby (stdlib only, zero external gems).
#
# Usage:
#   ruby examples/clients/ruby_demo.rb
#   MARKEE_URL=http://127.0.0.1:7433 MARKEE_TOKEN=secret ruby examples/clients/ruby_demo.rb

require "json"
require "net/http"
require "uri"

BASE_URL = (ENV["MARKEE_URL"] || "http://127.0.0.1:7433").sub(%r{/+$}, "")
TOKEN = ENV["MARKEE_TOKEN"]

def api(method, path, body = nil)
  uri = URI("#{BASE_URL}#{path}")
  req_class = method == "POST" ? Net::HTTP::Post : Net::HTTP::Get
  req = req_class.new(uri)
  req["Authorization"] = "Bearer #{TOKEN}" if TOKEN && !TOKEN.empty?
  unless body.nil?
    req["Content-Type"] = "application/json"
    req.body = JSON.generate(body)
  end

  Net::HTTP.start(uri.host, uri.port, use_ssl: uri.scheme == "https", read_timeout: 10) do |http|
    resp = http.request(req)
    raise "#{method} #{path} -> HTTP #{resp.code}: #{resp.body}" if resp.code.to_i >= 400
    resp.body.to_s.empty? ? nil : JSON.parse(resp.body)
  end
end

info = api("GET", "/info")
w = (info["width"] || 72).to_i
puts "Connected to markee (#{w}x#{info['height'] || 16}) at #{BASE_URL}"

# 1. Draw a scene with icon, text, and a sparkline.
api("POST", "/draw?transition=fade", [
  { op: "clear" },
  { op: "icon", name: "heart", x: 2, y: 4, color: "#ff3355" },
  { op: "text", x: 12, y: 1, text: "RUBY", font: "3x5", color: "#ff3355" },
  { op: "text", x: 12, y: 9, text: "READY", font: "3x5", color: "#c8d0dc" },
  {
    op: "sparkline",
    x: [40, w - 28].max,
    y: 2,
    w: 26,
    h: 12,
    values: [2, 3, 6, 5, 9, 8, 11, 10],
    color: "#ff6688",
  },
])
sleep 2.0

# 2. Show a 3-second transient notification (previous scene auto-restores).
api("POST", "/notify", {
  text: "HELLO RUBY!",
  color: "#ff6688",
  ttl: 3,
  sound: "chime",
})
sleep 3.2

# 3. Interactive click counter via long-polling /events.
since = (api("GET", "/events?since=0")["last_id"] || 0).to_i
clicks = 0

draw_counter = lambda do
  api("POST", "/draw", [
    { op: "clear" },
    { op: "text", y: 1, text: "CLICK MARKEE", font: "3x5", color: "#9aa4b0" },
    { op: "text", y: 8, text: "CLICKS: #{clicks}", font: "6x8", color: "#ff3355" },
  ])
end

draw_counter.call
puts "Click the markee display (Ctrl-C to exit)..."
begin
  loop do
    ev = api("GET", "/events?since=#{since}&wait=5000")
    since = (ev["last_id"] || since).to_i
    (ev["events"] || []).each do |item|
      if %w[click button].include?(item["type"])
        clicks += 1
        draw_counter.call
      end
    end
  end
rescue Interrupt
  puts "\nStopped."
end
