# Each route names the Rack body kind it produces, because that decides how
# mod_rb sends it (finite: to_ary or to_path; stream: each only; call: a
# Streaming Body, call(stream) without each).
Rails.application.routes.draw do
  root "pages#index"                                          # finite (template)

  # Responses (public, bounded by RbTest::PUBLIC_MAX_*)
  get "render/:kb", to: "pages#render_kb", as: :render_kb     # finite (template of :kb KB)
  get "data/:kb", to: "pages#data", as: :data                 # finite (send_data, to_ary)
  get "file/small", to: "pages#file_small"                    # finite (send_file, to_path)
  get "enum", to: "pages#enum"                                # stream (Enumerator)
  get "sse", to: "stream#sse"                                 # stream (ActionController::Live)
  get "template_stream", to: "stream#template_stream"         # stream (render stream: true)

  # Requests
  post "upload", to: "uploads#upload"                         # multipart: size + SHA-256 per part
  post "raw", to: "uploads#raw"                               # any body, chunked too

  # State
  get "cookies", to: "pages#cookies_show"
  get "cookies/set", to: "pages#cookies_set"
  get "session/incr", to: "pages#session_incr"
  get "redirect/:kind", to: "pages#redirect_kind", as: :redirect_kind
  get "form", to: "pages#form"
  post "form", to: "pages#form_submit"
  get "env", to: "pages#env_info", as: :env_info
  get "version", to: "pages#version_info"                    # finite (render json)

  # Benchmark (test/bench); bench/rack is answered in config.ru, before Rails
  get "bench/hello", to: "bench#hello"                       # finite (render plain)
  get "bench/json", to: "bench#json"                         # finite (render json, about 1 KB)

  # Heavy: can tie up workers; reachable from the internal nets only (the front)
  scope "heavy", controller: "heavy", as: "heavy" do
    get "slow"                                                # sleep in the action
    get "slow_body"                                           # stream with long gaps (idle timeout)
    get "raise", action: :raise_action                        # finite 500 (error page)
    get "raise_in_body"                                       # stream, raises after its first chunk
    get "kill"                                                # Thread.current.kill in the action
    get "gc"                                                  # GC.start (finding 51)
    get "bundle"                                              # the bundle's Gemfile, Rails.root, Dir.pwd (FILE_MODE)
    get "swallow"                                             # rescues Timeout::Error and answers
    get "huge_data/:mb", action: :huge_data                   # finite (send_data), up to 1 GB
    get "huge_file/:mb", action: :huge_file                   # finite (send_file), up to 1 GB
    get "finite_raise/:kb", to: FiniteRaiseBody               # finite (to_ary), raises after its first chunk
    match "call/:mode", to: Rack::Lint.new(StreamCallBody), via: %i[get post] # call (step 5b), behind Rack::Lint
    get "sse_long", to: "heavy_stream#sse_long"               # stream (Live), no time cap
    get "live_kill", to: "heavy_stream#live_kill"             # stream (Live) that never ends
    get "reload_token"                                        # changes on each reload
    get "reload_touch"                                        # forces the next reload
    get "output"                                              # finding 29: writes to stdout and stderr
    get "headers", action: :header_env                        # finding 34: env keys of the request headers (render json)
    get "errors_keep"                                         # finding 35: keeps rack.errors in a global
    get "errors_use"                                          # finding 35: writes to the kept rack.errors
    get "errors_thread"                                       # finding 35: a thread writes to rack.errors after the response
    get "status/:s", to: StatusBody                           # finding 37: status :s, a body that looks like a response
    get "hop", to: HopBody                                    # finding 36: a hop-by-hop header of the app's own (?h=)
    post "upload", to: "uploads#upload"
    post "raw", to: "uploads#raw"
    post "raw_fail", to: "uploads#raw_fail"                  # reads, then raises/kills/sleeps
  end

  # Step 5c (heavy): file bodies and X-Sendfile (RubySendfileRoot in the fixture)
  scope "heavy/sf", controller: "sendfile", as: "sendfile" do
    get "xsendfile"                                           # X-Sendfile header, empty body
    get "narrow/xsendfile", action: :xsendfile                # another root only (narrowed)
    get "outside/:mb", action: :outside                       # finite (send_file, to_path outside the roots)
    get "via_link/:mb", action: :via_link                     # finite (send_file through a junction/symlink)
    get "deleted/:mb", action: :deleted                       # finite (send_file, deleted while sent)
  end
  mount Rack::Files.new(Rails.root.join("tmp", "fixtures").to_s), at: "/heavy/sf/files" # to_path; 206 bodies are each-only

  # Finding 18 (heavy, RBTEST_CRASH=1 only): each kind ends the process
  get "heavy/crash/:kind", to: "crash#crash" if RbTest::CRASH

  # Stage D (heavy, RBTEST_CABLE=1 only): broadcasts through solid_cable
  if RbTest::CABLE
    scope "heavy/cable", controller: "cable", as: "cable" do
      post "broadcast"                                        # finite; n broadcasts (1..1000)
      get "status"                                            # finite (JSON)
      post "thread_abort"                                     # finite; a thread that raises under abort_on_exception
      post "thread_exit"                                      # finite; a thread that calls exit (SystemExit)
      post "main_raise"                                       # finite; a thread that raises into Thread.main
      post "trap_signal"                                      # finite; Signal.trap at runtime (sig, mode); answers the pid
    end
  end
end
