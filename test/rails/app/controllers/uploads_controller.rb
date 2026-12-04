require "digest"

# Uploads answer with what arrived: sizes and SHA-256, never the content.
class UploadsController < ApplicationController
  skip_forgery_protection

  # multipart/form-data: every uploaded file, at any depth of the params.
  def upload
    parts = []
    collect = lambda do |key, v|
      case v
      when ActionDispatch::Http::UploadedFile
        parts << { name: key, filename: v.original_filename, size: v.size,
                   sha256: Digest::SHA256.file(v.tempfile.path).hexdigest }
      when Hash then v.each { |k, x| collect.call("#{key}[#{k}]", x) }
      when Array then v.each { |x| collect.call("#{key}[]", x) }
      end
    end
    request.request_parameters.each { |k, v| collect.call(k, v) }
    render json: { parts: parts, content_length: request.content_length }
  end

  # Any body (also Transfer-Encoding: chunked). ?mode= picks how rack.input
  # is read, so every method the Rack SPEC requires is exercised:
  # read (64 KB pieces, the default), readbuf (the same into one buffer),
  # readall (read with no length), gets, each, rewind (read all, rewind,
  # read all again; both passes must agree).
  def raw
    input = request.env["rack.input"]
    d, size = digest_input(input, params[:mode].to_s)
    render json: { size: size, sha256: d.hexdigest, content_length: request.content_length,
                   transfer_encoding: request.headers["Transfer-Encoding"],
                   input_class: input.class.name }
  end

  # Heavy only: reads ?after= bytes, then fails as ?then= says (raise, kill,
  # sleep:<seconds>), so a row can check that the spooled body goes away on
  # every path.
  def raw_fail
    input = request.env["rack.input"]
    left = params[:after].to_i
    while left > 0 && (piece = input.read([left, 65_536].min))
      left -= piece.bytesize
    end
    case params[:then].to_s
    when "kill" then Thread.current.kill
    when /\Asleep:(\d+(?:\.\d+)?)\z/ then sleep Regexp.last_match(1).to_f
    else raise "uploads/raw_fail after #{params[:after].to_i} bytes"
    end
    render plain: "not reached\n"
  end

  private

  def digest_input(input, mode)
    d = Digest::SHA256.new
    size = 0
    take = ->(s) { size += s.bytesize; d << s }
    case mode
    when "readbuf"
      buf = +""
      take.call(buf) while input.read(65_536, buf)
    when "readall" then take.call(input.read)
    when "gets"
      while (line = input.gets) do take.call(line) end
    when "each" then input.each { |line| take.call(line) }
    when "rewind"
      first = Digest::SHA256.hexdigest(input.read)
      input.rewind
      take.call(input.read)
      raise "rewind: the second pass differs" unless d.hexdigest == first
    else
      while (piece = input.read(65_536)) do take.call(piece) end
    end
    [d, size]
  end
end
