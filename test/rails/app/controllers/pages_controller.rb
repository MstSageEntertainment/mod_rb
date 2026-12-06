class PagesController < ApplicationController
  def index; end

  # A template of about :kb KB (finite: Rack::ETag turns it into an Array).
  def render_kb
    @lines = int_param(:kb, 1, RbTest::PUBLIC_MAX_BYTES / 1024) * 1024 / 64
  end

  # send_data of :kb KB of the fixture content (finite, to_ary).
  def data
    bytes = int_param(:kb, 1, RbTest::PUBLIC_MAX_BYTES / 1024) * 1024
    block = Fixtures::LINE * (bytes / Fixtures::LINE.bytesize + 1)
    send_data block.byteslice(0, bytes), type: "application/octet-stream", disposition: "inline"
  end

  # send_file of a 1 MiB fixture (finite, to_path).
  def file_small
    send_file Fixtures.path(1), type: "application/octet-stream", disposition: "inline"
  end

  # An Enumerator body (stream): n lines, gap seconds apart, n * gap capped.
  def enum
    n = int_param(:n, 1, 1000)
    gap = float_param(:gap, 0.0, 0.0, RbTest::PUBLIC_MAX_SECONDS / n)
    headers["content-type"] = "text/plain"
    self.response_body = Enumerator.new do |y|
      n.times { |i| y << "line #{i}\n"; sleep gap if gap > 0 }
    end
  end

  # Cookies of each kind; values are fixed test strings.
  def cookies_set
    cookies[:rbtest_plain] = "plain-value"
    cookies.signed[:rbtest_signed] = "signed-value"
    cookies.encrypted[:rbtest_encrypted] = "encrypted-value"
    render plain: "set\n"
  end

  def cookies_show
    render json: {
      plain: cookies[:rbtest_plain],
      signed: cookies.signed[:rbtest_signed],
      encrypted: cookies.encrypted[:rbtest_encrypted]
    }
  end

  def session_incr
    session[:count] = session[:count].to_i + 1
    render plain: "count #{session[:count]}\n"
  end

  def redirect_kind
    case params[:kind]
    when "path" then redirect_to env_info_path
    when "url" then redirect_to env_info_url
    when "permanent" then redirect_to env_info_path, status: :moved_permanently
    else head :not_found
    end
  end

  def form; end

  # CSRF-protected; answers 303 back to the form with a flash.
  def form_submit
    flash[:notice] = "received #{params[:value].to_s[0, 40]}"
    redirect_to "#{request.script_name}/form", status: :see_other
  end

  # What the app sees of its mount and request; no headers, no environment.
  def env_info
    render json: {
      script_name: request.script_name,
      path_info: request.path_info,
      url: request.url,
      base_url: request.base_url,
      root_url: root_url,
      protocol: request.protocol,
      remote_ip: request.remote_ip,
      server: request.env["SERVER_SOFTWARE"].to_s[0, 80]
    }
  end

  # Item 12: the server's ModRb::VERSION and ModRb::REVISION (nil elsewhere).
  def version_info
    render json: {
      version: defined?(ModRb::VERSION) ? ModRb::VERSION : nil,
      revision: defined?(ModRb::REVISION) ? ModRb::REVISION : nil
    }
  end
end
