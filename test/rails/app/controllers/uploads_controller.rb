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

  # Any body (also Transfer-Encoding: chunked), read in 64 KB pieces.
  def raw
    d = Digest::SHA256.new
    size = 0
    input = request.body
    while (piece = input.read(65_536))
      size += piece.bytesize
      d << piece
    end
    render json: { size: size, sha256: d.hexdigest, content_length: request.content_length,
                   transfer_encoding: request.headers["Transfer-Encoding"] }
  end
end
