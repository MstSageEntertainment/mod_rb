# Step 5c rows: file bodies (send_file's to_path) and X-Sendfile headers.
# Reachable under /heavy/sf only. The fixture's RubySendfileRoot is
# tmp/fixtures (and tmp/narrow alone under /heavy/sf/narrow); tmp/outside is
# outside every root. Paths are chosen by ?kind=, never taken from the client.
class SendfileController < ApplicationController
  # X-Sendfile with no body of its own (head), as Rack::Sendfile would send it.
  # ?kind= inside | narrow | outside | relative | missing | dir | link
  # ?status= the response status (default 200); ?cr=1 adds a Content-Range.
  def xsendfile
    mb = int_param(:mb, 1, RbTest::HEAVY_MAX_MB)
    path =
      case params[:kind].to_s
      when "narrow" then Fixtures.path(mb, dir: "narrow")
      when "outside" then Fixtures.path(mb, dir: "outside")
      when "relative" then "tmp/fixtures/#{mb}m.bin"
      when "missing" then Rails.root.join("tmp", "fixtures", "missing.bin").to_s
      when "dir" then Rails.root.join("tmp", "fixtures").to_s
      when "link" then Fixtures.link_path(mb)
      else Fixtures.path(mb)
      end
    response.headers["X-Sendfile"] = path
    response.headers["Content-Range"] = "bytes 0-9/#{mb * Fixtures::MIB}" if params[:cr] == "1"
    head(params.key?(:status) ? int_param(:status, 100, 599) : 200)
  end

  # send_file of a file under no root: to_path is refused, each sends it.
  def outside
    send_file Fixtures.path(int_param(:mb, 1, RbTest::HEAVY_MAX_MB), dir: "outside"),
              type: "application/octet-stream", disposition: "inline"
  end

  # send_file through a junction (Windows) or symlink inside tmp/fixtures that
  # points to tmp/outside: the final path is outside, so each sends it.
  def via_link
    send_file Fixtures.link_path(int_param(:mb, 1, RbTest::HEAVY_MAX_MB)),
              type: "application/octet-stream", disposition: "inline"
  end

  # send_file of a fresh copy that the app deletes 0.3 s later, while httpd is
  # still sending it. X-Fixture-Name says which, so a row can check it's gone.
  def deleted
    mb = int_param(:mb, 1, RbTest::HEAVY_MAX_MB)
    name = "del-#{SecureRandom.hex(6)}.bin"
    copy = Rails.root.join("tmp", "fixtures", name).to_s
    FileUtils.cp(Fixtures.path(mb), copy)
    Thread.new do
      sleep 0.3
      File.delete(copy)
    rescue SystemCallError => e
      Rails.logger.warn("sendfile/deleted: #{e.class}")
    end
    response.headers["X-Fixture-Name"] = name
    send_file copy, type: "application/octet-stream", disposition: "inline"
  end
end
