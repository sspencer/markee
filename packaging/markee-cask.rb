cask "markee" do
  version "1.1.1"
  sha256 :no_check

  url "https://github.com/sspencer/markee/releases/download/v#{version}/Markee-#{version}.dmg"
  name "Markee"
  desc "Simulated 72x16 24-bit RGB LED matrix display with HTTP API and macOS integration"
  homepage "https://github.com/sspencer/markee"

  depends_on macos: ">= :monterey"

  app "Markee.app"
  binary "#{appdir}/Markee.app/Contents/MacOS/markee"

  zap trash: [
    "~/.config/markee",
    "~/.local/state/markee",
  ]
end
