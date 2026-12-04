class ApplicationController < ActionController::Base
  private

  # An Integer parameter clamped to min..max (bad input gets min).
  def int_param(name, min, max)
    Integer(params[name], exception: false).to_i.clamp(min, max)
  end

  def float_param(name, default, min, max)
    (Float(params[name], exception: false) || default).clamp(min, max)
  end
end
