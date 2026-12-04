require "securerandom"

# Evaluated again on each development reload, so TOKEN shows whether one ran.
module ReloadMarker
  TOKEN = SecureRandom.hex(8)
end
